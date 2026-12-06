//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: The guest window and its engine arena (see tier0/guestwindow.h).
//
//=============================================================================//

#include "pch_tier0.h"
#include "tier0/guestwindow.h"
#include "tier0/guestheap.h"

#ifdef GUESTWINDOW_REFS

#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <string>
#include <unordered_set>

uint8 *g_pGuestWindowBase = NULL;
GuestWindowShadow *g_pGuestWindowShadow = NULL;
static GuestWindowResolveFn s_pResolver;

namespace
{

const uint64 kWindowSize = (uint64)1 << 32;
// Engine records live in [0x60000000, 0x80000000): below 2 GiB, because mod
// code may treat addresses as signed, and away from the PE images at 0x10000000
// and the guest heaps that grow up from 64 KiB.
const uint32 kArenaStart = 0x60000000u;
const uint32 kArenaEnd = 0x80000000u;
const size_t kCommitStep = 1u << 20;
const size_t kHeader = 16;
const size_t kSmallLimit = 32 * 1024;
const size_t kSlab = 256 * 1024;
const size_t kPage = 16 * 1024;
const uint32 kMagic = 0x57474e44u; // "DNGW"

// Size classes: 16-byte steps to 1 KiB, then eight steps per doubling to 32 KiB.
const int kClassCount = 64 + 5 * 8;

struct BlockHeader
{
	uint64 nSize;	// usable bytes
	uint32 nClass;	// size class, or kClassCount for a page run
	uint32 nMagic;
};
static_assert( sizeof( BlockHeader ) == kHeader, "block header size" );

struct FreeBlock
{
	FreeBlock *pNext;
};

struct FreeRun
{
	FreeRun *pNext;
	size_t nBytes; // whole run including the header
};

pthread_mutex_t s_Lock = PTHREAD_MUTEX_INITIALIZER;
pthread_once_t s_ReserveOnce = PTHREAD_ONCE_INIT;
uint8 *s_pBump;			// next unused arena byte
uint8 *s_pCommitted;	// end of the committed part of the arena
uint8 *s_pArenaEnd;
FreeBlock *s_FreeLists[kClassCount];
uint8 *s_pSlabCursor[kClassCount];
uint8 *s_pSlabEnd[kClassCount];
FreeRun *s_pFreeRuns;

size_t ClassSize( int nClass )
{
	if ( nClass < 64 )
		return ( nClass + 1 ) * 16;
	int nOctave = ( nClass - 64 ) / 8;		// 0: 1..2 KiB, 4: 16..32 KiB
	int nStep = ( nClass - 64 ) % 8 + 1;
	size_t nBase = (size_t)1024 << nOctave;
	return nBase + nStep * ( nBase / 8 );
}

int ClassFor( size_t nSize )
{
	if ( nSize <= 1024 )
		return nSize ? (int)( ( nSize + 15 ) / 16 ) - 1 : 0;
	for ( int nClass = 64; nClass < kClassCount; ++nClass )
	{
		if ( ClassSize( nClass ) >= nSize )
			return nClass;
	}
	return kClassCount;
}

void Reserve()
{
	// Reserve twice the window and keep the 4 GiB-aligned middle.
	void *pReservation = mmap( NULL, 2 * kWindowSize, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0 );
	if ( pReservation == MAP_FAILED )
	{
		fprintf( stderr, "tier0: cannot reserve the 4 GiB guest window\n" );
		return;
	}
	uintp nStart = (uintp)pReservation;
	uintp nAligned = ( nStart + kWindowSize - 1 ) & ~( kWindowSize - 1 );
	if ( nAligned > nStart )
		munmap( pReservation, nAligned - nStart );
	munmap( (void *)( nAligned + kWindowSize ), kWindowSize - ( nAligned - nStart ) );

	// One 16-byte shadow per 4-byte guest slot: 16 GiB of address space that the
	// system only backs where it is written.
	void *pShadow = mmap( NULL, ( kWindowSize / 4 ) * sizeof( GuestWindowShadow ), PROT_READ | PROT_WRITE,
						  MAP_PRIVATE | MAP_ANON, -1, 0 );
	if ( pShadow == MAP_FAILED )
	{
		fprintf( stderr, "tier0: cannot reserve the guest window shadow\n" );
		munmap( (void *)nAligned, kWindowSize );
		return;
	}
	g_pGuestWindowShadow = (GuestWindowShadow *)pShadow;

	uint8 *pBase = (uint8 *)nAligned;
	s_pBump = s_pCommitted = pBase + kArenaStart;
	s_pArenaEnd = pBase + kArenaEnd;
	__atomic_store_n( &g_pGuestWindowBase, pBase, __ATOMIC_RELEASE );
}

// Called with s_Lock held. Returns nBytes of fresh arena, page aligned.
uint8 *TakeArena( size_t nBytes )
{
	nBytes = ( nBytes + kPage - 1 ) & ~( kPage - 1 );
	if ( (size_t)( s_pArenaEnd - s_pBump ) < nBytes )
		return NULL;
	uint8 *pResult = s_pBump;
	s_pBump += nBytes;
	if ( s_pBump > s_pCommitted )
	{
		size_t nCommit = ( ( s_pBump - s_pCommitted ) + kCommitStep - 1 ) & ~( kCommitStep - 1 );
		if ( nCommit > (size_t)( s_pArenaEnd - s_pCommitted ) )
			nCommit = s_pArenaEnd - s_pCommitted;
		if ( mprotect( s_pCommitted, nCommit, PROT_READ | PROT_WRITE ) != 0 )
		{
			s_pBump = pResult;
			return NULL;
		}
		s_pCommitted += nCommit;
	}
	return pResult;
}

// Called with s_Lock held.
void *AllocLocked( size_t nSize )
{
	int nClass = ClassFor( nSize );
	if ( nClass < kClassCount )
	{
		size_t nBlock = kHeader + ClassSize( nClass );
		BlockHeader *pHeader;
		if ( FreeBlock *pFree = s_FreeLists[nClass] )
		{
			s_FreeLists[nClass] = pFree->pNext;
			pHeader = (BlockHeader *)pFree - 1;
			memset( pFree, 0, ClassSize( nClass ) );
		}
		else
		{
			if ( (size_t)( s_pSlabEnd[nClass] - s_pSlabCursor[nClass] ) < nBlock )
			{
				size_t nSlab = nBlock > kSlab / 4 ? nBlock * 4 : kSlab;
				uint8 *pSlab = TakeArena( nSlab );
				if ( !pSlab )
					return NULL;
				s_pSlabCursor[nClass] = pSlab;
				s_pSlabEnd[nClass] = pSlab + ( ( nSlab + kPage - 1 ) & ~( kPage - 1 ) );
			}
			pHeader = (BlockHeader *)s_pSlabCursor[nClass];
			s_pSlabCursor[nClass] += nBlock;
		}
		pHeader->nSize = ClassSize( nClass );
		pHeader->nClass = nClass;
		pHeader->nMagic = kMagic;
		return pHeader + 1;
	}

	// Page runs for large blocks: first fit from freed runs, else fresh arena.
	size_t nRun = ( nSize + kHeader + kPage - 1 ) & ~( kPage - 1 );
	uint8 *pRun = NULL;
	for ( FreeRun **ppLink = &s_pFreeRuns; *ppLink; ppLink = &( *ppLink )->pNext )
	{
		FreeRun *pFree = *ppLink;
		if ( pFree->nBytes < nRun )
			continue;
		if ( pFree->nBytes == nRun )
		{
			*ppLink = pFree->pNext;
		}
		else
		{
			FreeRun *pRest = (FreeRun *)( (uint8 *)pFree + nRun );
			pRest->pNext = pFree->pNext;
			pRest->nBytes = pFree->nBytes - nRun;
			*ppLink = pRest;
		}
		pRun = (uint8 *)pFree;
		memset( pRun, 0, nRun );
		break;
	}
	if ( !pRun )
		pRun = TakeArena( nRun );
	if ( !pRun )
		return NULL;
	BlockHeader *pHeader = (BlockHeader *)pRun;
	pHeader->nSize = nRun - kHeader;
	pHeader->nClass = kClassCount;
	pHeader->nMagic = kMagic;
	return pHeader + 1;
}

BlockHeader *HeaderOf( void *pMem )
{
	BlockHeader *pHeader = (BlockHeader *)pMem - 1;
	if ( !GuestWindow_Contains( pMem ) || pHeader->nMagic != kMagic )
	{
		fprintf( stderr, "tier0: %p is not a guest window allocation\n", pMem );
		abort();
	}
	return pHeader;
}

void FreeLocked( void *pMem )
{
	BlockHeader *pHeader = HeaderOf( pMem );
	if ( pHeader->nClass < (uint32)kClassCount )
	{
		FreeBlock *pFree = (FreeBlock *)pMem;
		pFree->pNext = s_FreeLists[pHeader->nClass];
		s_FreeLists[pHeader->nClass] = pFree;
		return;
	}
	FreeRun *pRun = (FreeRun *)pHeader;
	pRun->nBytes = pHeader->nSize + kHeader;
	pRun->pNext = s_pFreeRuns;
	s_pFreeRuns = pRun;
	// Let the system reclaim the pages; a reused run is cleared again.
	if ( pRun->nBytes > kPage )
		madvise( (uint8 *)pRun + kPage, pRun->nBytes - kPage, MADV_FREE );
}

struct StringHash
{
	size_t operator()( const char *p ) const { return std::hash<std::string>()( p ); }
};
struct StringEqual
{
	bool operator()( const char *a, const char *b ) const { return strcmp( a, b ) == 0; }
};
std::unordered_set<const char *, StringHash, StringEqual> *s_pStrings;

} // namespace

uint8 *GuestWindow_Base()
{
	pthread_once( &s_ReserveOnce, Reserve );
	return g_pGuestWindowBase;
}

void *GuestWindow_Alloc( size_t nSize )
{
	if ( !GuestWindow_Base() )
		return NULL;
	pthread_mutex_lock( &s_Lock );
	void *pResult = AllocLocked( nSize );
	pthread_mutex_unlock( &s_Lock );
	if ( !pResult )
		fprintf( stderr, "tier0: the guest window arena is out of space (%zu bytes)\n", nSize );
	return pResult;
}

void GuestWindow_Free( void *pMem )
{
	if ( !pMem )
		return;
	pthread_mutex_lock( &s_Lock );
	FreeLocked( pMem );
	pthread_mutex_unlock( &s_Lock );
}

size_t GuestWindow_Size( const void *pMem )
{
	return pMem ? HeaderOf( (void *)pMem )->nSize : 0;
}

void *GuestWindow_Realloc( void *pMem, size_t nSize )
{
	if ( !pMem )
		return GuestWindow_Alloc( nSize );
	if ( !nSize )
	{
		GuestWindow_Free( pMem );
		return NULL;
	}
	size_t nOld = GuestWindow_Size( pMem );
	if ( nSize <= nOld && ClassFor( nSize ) == ClassFor( nOld ) )
		return pMem;
	void *pNew = GuestWindow_Alloc( nSize );
	if ( pNew )
	{
		memcpy( pNew, pMem, nOld < nSize ? nOld : nSize );
		GuestWindow_Free( pMem );
	}
	return pNew;
}

const char *GuestWindow_String( const char *pString )
{
	if ( !pString )
		return NULL;
	if ( GuestWindow_Contains( pString ) )
		return pString;
	if ( !GuestWindow_Base() )
		return NULL;
	pthread_mutex_lock( &s_Lock );
	if ( !s_pStrings )
		s_pStrings = new std::unordered_set<const char *, StringHash, StringEqual>;
	const char *pResult;
	auto it = s_pStrings->find( pString );
	if ( it != s_pStrings->end() )
	{
		pResult = *it;
	}
	else
	{
		size_t nLength = strlen( pString ) + 1;
		char *pCopy = (char *)AllocLocked( nLength );
		if ( pCopy )
		{
			memcpy( pCopy, pString, nLength );
			s_pStrings->insert( pCopy );
		}
		pResult = pCopy;
	}
	pthread_mutex_unlock( &s_Lock );
	return pResult;
}

void GuestWindow_SetResolver( GuestWindowResolveFn pResolver )
{
	__atomic_store_n( &s_pResolver, pResolver, __ATOMIC_RELEASE );
}

void *GuestWindow_Resolve( uint32 nGuest, const char *pType )
{
	GuestWindowResolveFn pResolver = __atomic_load_n( &s_pResolver, __ATOMIC_ACQUIRE );
	return nGuest && pResolver ? pResolver( nGuest, pType ) : NULL;
}

uint32 g_nGuestWindowResolveEpoch = 1;

void GuestWindow_InvalidateResolved()
{
	__atomic_add_fetch( &g_nGuestWindowResolveEpoch, 1, __ATOMIC_ACQ_REL );
}

static thread_local const void *t_pNotedRecord;
static thread_local const char *t_pNotedType;

void GuestWindow_NoteRecord( const void *p, const char *pType )
{
	t_pNotedRecord = p;
	t_pNotedType = pType;
}

const char *GuestWindow_RecordType( const void *p )
{
	return p && p == t_pNotedRecord ? t_pNotedType : NULL;
}

static GuestHeapFuncs_t s_GuestHeap;

void GuestHeap_Install( const GuestHeapFuncs_t *pFuncs )
{
	if ( pFuncs )
		s_GuestHeap = *pFuncs;
	else
		memset( &s_GuestHeap, 0, sizeof( s_GuestHeap ) );
}

uint32 GuestHeap_Alloc( size_t nSize )
{
	return s_GuestHeap.pAlloc ? s_GuestHeap.pAlloc( nSize, 0 ) : 0;
}

uint32 GuestHeap_Realloc( uint32 nGuest, size_t nSize )
{
	if ( !s_GuestHeap.pRealloc )
		return 0;
	return nGuest ? s_GuestHeap.pRealloc( nGuest, nSize ) : s_GuestHeap.pAlloc( nSize, 0 );
}

void GuestHeap_Free( uint32 nGuest )
{
	if ( nGuest && s_GuestHeap.pFree )
		s_GuestHeap.pFree( nGuest );
}

void GuestWindow_ArenaRange( uint32 *pStart, uint32 *pEnd )
{
	*pStart = kArenaStart;
	*pEnd = kArenaEnd;
}

//-----------------------------------------------------------------------------
// Foreign modules. The x86bridge host library sits next to tier0 and is loaded
// the first time a PE32 game library is found.
//-----------------------------------------------------------------------------
namespace
{

struct HostLibrary
{
	void *( *pLoad )( const char *pPath );
	int ( *pUnload )( void *hModule ); // returns the references left
	ForeignCreateInterfaceFn ( *pFactory )( void *hModule );
	uint32 ( *pCreateRaw )( void *hModule, const char *pName, int *pReturnCode );
	int ( *pAdapted )( void );
	void ( *pShutdown )( void );
	bool bTried;
	bool bLoaded;
};
HostLibrary s_Host;
pthread_mutex_t s_HostLock = PTHREAD_MUTEX_INITIALIZER;
std::unordered_set<const void *> *s_pForeignModules;

bool LoadHostLibrary()
{
	pthread_mutex_lock( &s_HostLock );
	if ( !s_Host.bTried )
	{
		s_Host.bTried = true;
		Dl_info info;
		char szPath[4096] = "libx86bridge_host" DLL_EXT_STRING;
		if ( dladdr( (void *)&LoadHostLibrary, &info ) && info.dli_fname )
		{
			const char *pSlash = strrchr( info.dli_fname, '/' );
			if ( pSlash )
				snprintf( szPath, sizeof( szPath ), "%.*s/libx86bridge_host" DLL_EXT_STRING,
						  (int)( pSlash - info.dli_fname ), info.dli_fname );
		}
		void *hLibrary = dlopen( szPath, RTLD_NOW | RTLD_LOCAL );
		if ( !hLibrary )
		{
			Warning( "Cannot load the x86bridge host library %s: %s\n", szPath, dlerror() );
		}
		else
		{
			s_Host.pLoad = (void *( * )( const char * ))dlsym( hLibrary, "x86bh_load" );
			s_Host.pUnload = (int ( * )( void * ))dlsym( hLibrary, "x86bh_unload" );
			s_Host.pFactory = (ForeignCreateInterfaceFn( * )( void * ))dlsym( hLibrary, "x86bh_factory" );
			s_Host.pCreateRaw = (uint32( * )( void *, const char *, int * ))dlsym( hLibrary, "x86bh_create_interface_raw" );
			s_Host.pAdapted = (int ( * )( void ))dlsym( hLibrary, "x86bh_factories_adapted" );
			s_Host.pShutdown = (void ( * )( void ))dlsym( hLibrary, "x86bh_shutdown" );
			s_Host.bLoaded = s_Host.pLoad && s_Host.pUnload && s_Host.pFactory && s_Host.pCreateRaw &&
							 s_Host.pAdapted && s_Host.pShutdown;
			if ( !s_Host.bLoaded )
				Warning( "%s lacks the x86bh_* entry points\n", szPath );
		}
	}
	bool bLoaded = s_Host.bLoaded;
	pthread_mutex_unlock( &s_HostLock );
	return bLoaded;
}

} // namespace

bool Plat_IsForeignModuleFile( const char *pPath )
{
	int fd = open( pPath, O_RDONLY );
	if ( fd < 0 )
		return false;
	unsigned char header[64];
	bool bResult = false;
	if ( pread( fd, header, sizeof( header ), 0 ) == (ssize_t)sizeof( header ) && header[0] == 'M' && header[1] == 'Z' )
	{
		uint32 nPE = header[60] | ( header[61] << 8 ) | ( header[62] << 16 ) | ( (uint32)header[63] << 24 );
		unsigned char pe[24];
		if ( nPE < 0x10000 && pread( fd, pe, sizeof( pe ), nPE ) == (ssize_t)sizeof( pe ) )
		{
			// "PE\0\0", IMAGE_FILE_MACHINE_I386, PE32 optional header magic follows.
			bResult = !memcmp( pe, "PE\0\0", 4 ) && pe[4] == 0x4c && pe[5] == 0x01;
		}
	}
	close( fd );
	return bResult;
}

void *Plat_LoadForeignModule( const char *pPath )
{
	if ( !GuestWindow_Base() || !LoadHostLibrary() )
		return NULL;
	void *hModule = s_Host.pLoad( pPath );
	if ( hModule )
	{
		pthread_mutex_lock( &s_HostLock );
		if ( !s_pForeignModules )
			s_pForeignModules = new std::unordered_set<const void *>;
		s_pForeignModules->insert( hModule );
		pthread_mutex_unlock( &s_HostLock );
	}
	return hModule;
}

bool Plat_IsForeignModule( const void *hModule )
{
	if ( !hModule || !s_Host.bLoaded )
		return false;
	pthread_mutex_lock( &s_HostLock );
	bool bResult = s_pForeignModules && s_pForeignModules->count( hModule );
	pthread_mutex_unlock( &s_HostLock );
	return bResult;
}

void Plat_UnloadForeignModule( void *hModule )
{
	if ( !Plat_IsForeignModule( hModule ) || s_Host.pUnload( hModule ) > 0 )
		return;
	pthread_mutex_lock( &s_HostLock );
	s_pForeignModules->erase( hModule );
	pthread_mutex_unlock( &s_HostLock );
}

ForeignCreateInterfaceFn Plat_GetForeignFactory( void *hModule )
{
	return Plat_IsForeignModule( hModule ) ? s_Host.pFactory( hModule ) : NULL;
}

uint32 Plat_ForeignCreateInterfaceRaw( void *hModule, const char *pName, int *pReturnCode )
{
	if ( !Plat_IsForeignModule( hModule ) )
	{
		if ( pReturnCode )
			*pReturnCode = 1; // IFACE_FAILED
		return 0;
	}
	return s_Host.pCreateRaw( hModule, pName, pReturnCode );
}

bool Plat_ForeignFactoriesAdapted()
{
	return s_Host.bLoaded && s_Host.pAdapted();
}

void Plat_ShutdownForeignModules()
{
	if ( !s_Host.bLoaded )
		return;
	s_Host.pShutdown();
	pthread_mutex_lock( &s_HostLock );
	if ( s_pForeignModules )
		s_pForeignModules->clear();
	pthread_mutex_unlock( &s_HostLock );
}

#endif // GUESTWINDOW_REFS
