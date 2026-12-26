//========= Copyright Valve Corporation, All rights reserved. ============//
//
// mtlinterop.mm: the one GL context tometal keeps, and what it is for.
//
//  1. Queries: ToGL reads a few limits from GL (texture sizes, uniform space, draw buffers) and tests
//     framebuffer formats with GL FBOs; tometal asks the same questions of the same kind of context
//     (legacy 2.1, accelerated) so the engine gets the same answers (mtld3d9.mm).
//  2. The Qt UI: BlackMesaUI renders QML with its own GL context, sharing objects with whatever GL context
//     is current when it starts (SDL's window context under ToGL). Under -metal this context is made
//     current on the main thread at device creation, so Qt shares with it. The engine's shareable UI
//     texture is an IOSurface: a Metal texture for the engine and a GL_TEXTURE_RECTANGLE texture (in this
//     share group) for Qt to render into.
//  3. Synchronisation: the engine holds the shareable texture's lock from its first bind in a frame until
//     after Present (shaderapi), and Qt glFinish()es before releasing it. tometal copies the IOSurface into a
//     private texture on a second queue at the first use in each frame and waits for that copy (well under
//     a millisecond), so the GPU never reads the IOSurface while Qt may be writing it.
//
//==================================================================================================


#include "mtlinternal.h"
#include "tier1/convar.h"

#include "tier0/memdbgon.h"

#ifndef GL_TEXTURE_RECTANGLE_ARB
#define GL_TEXTURE_RECTANGLE_ARB 0x84F5
#endif

static NSOpenGLContext *s_interopContext = nil;
static std::mutex s_interopMutex;

static NSOpenGLContext *InteropContext()
{
	std::lock_guard<std::mutex> lock( s_interopMutex );
	if ( !s_interopContext )
	{
		// Like SDL's game context under ToGL: legacy profile, accelerated, RGBA8.
		NSOpenGLPixelFormatAttribute attrs[] =
		{
			NSOpenGLPFAAccelerated,
			NSOpenGLPFAOpenGLProfile, NSOpenGLProfileVersionLegacy,
			NSOpenGLPFAColorSize, 24,
			NSOpenGLPFAAlphaSize, 8,
			NSOpenGLPFAAllowOfflineRenderers,
			0
		};
		NSOpenGLPixelFormat *pf = [[NSOpenGLPixelFormat alloc] initWithAttributes:attrs];
		if ( pf )
			s_interopContext = [[NSOpenGLContext alloc] initWithFormat:pf shareContext:nil];
		if ( !s_interopContext )
			Warning( "tometal: no GL interop context (Qt UI and GL capability queries will fail)\n" );
	}
	return s_interopContext;
}

CGLContextObj MtlInteropContext()
{
	NSOpenGLContext *ctx = InteropContext();
	return ctx ? [ctx CGLContextObj] : NULL;
}

bool MtlInteropInit()
{
	NSOpenGLContext *ctx = InteropContext();
	if ( !ctx )
		return false;
	// BlackMesaUI starts on this (the main) thread and shares with the current NSOpenGLContext.
	[ctx makeCurrentContext];

	// shaderapi rewrites glshaders.cfg (ToGL's pair cache) from QueryShaderPair at level changes and
	// shutdown. Metal has no pairs to report; keep the GL path's file as it is. (Not an archived cvar.)
	ConVarRef autosave( "mat_autosave_glshaders" );
	if ( autosave.IsValid() )
		autosave.SetValue( 0 );
	return true;
}

bool MtlCreateSharedTexture( CMtlDevice *dev, CMtlTex *tex )
{
	if ( tex->m_fmt->d3d != D3DFMT_A8R8G8B8 && tex->m_fmt->d3d != D3DFMT_X8R8G8B8 )
	{
		Warning( "tometal: shareable texture format 0x%x is not supported\n", tex->m_fmt->d3d );
		return false;
	}
	NSDictionary *props = @{
		(id)kIOSurfaceWidth : @( tex->m_width ),
		(id)kIOSurfaceHeight : @( tex->m_height ),
		(id)kIOSurfaceBytesPerElement : @4,
		(id)kIOSurfacePixelFormat : @( (uint32)'BGRA' ),
	};
	tex->m_ioSurface = IOSurfaceCreate( (__bridge CFDictionaryRef)props );
	if ( !tex->m_ioSurface )
		return false;

	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:tex->m_width height:tex->m_height mipmapped:NO];
	// Only Apple GPUs take shared-storage textures; an Intel or AMD GPU's IOSurface texture is managed.
	td.storageMode = MtlGpu().apple ? MTLStorageModeShared : MTLStorageModeManaged;
	td.usage = MTLTextureUsageShaderRead;
	tex->m_tex = [dev->m_device newTextureWithDescriptor:td iosurface:tex->m_ioSurface plane:0];

	NSOpenGLContext *ctx = InteropContext();
	if ( !tex->m_tex || !ctx )
		return false;
	CGLContextObj cgl = [ctx CGLContextObj];
	CGLContextObj prev = CGLGetCurrentContext();
	CGLSetCurrentContext( cgl );
	GLuint name = 0;
	glGenTextures( 1, &name );
	glBindTexture( GL_TEXTURE_RECTANGLE_ARB, name );
	CGLError err = CGLTexImageIOSurface2D( cgl, GL_TEXTURE_RECTANGLE_ARB, GL_RGBA8, tex->m_width, tex->m_height,
		GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, tex->m_ioSurface, 0 );
	glBindTexture( GL_TEXTURE_RECTANGLE_ARB, 0 );
	glFlush();
	CGLSetCurrentContext( prev );
	if ( err != kCGLNoError )
	{
		Warning( "tometal: CGLTexImageIOSurface2D failed (%d)\n", err );
		return false;
	}

	// The client notices a new UI texture by its handle's address (ProxyUIRootPanel::Paint compares the
	// pointer). A freed handle's address can come back for the next one, and then the client never tells
	// BlackMesaUI, which keeps rendering into the dead texture (the menu without its QML layer). Handles are
	// therefore never freed: one small struct per UI texture ever made (they are remade on resolution changes).
	static std::vector<GLMTexSharedHandle_t *> s_handles;
	tex->m_pSharedHandle = new GLMTexSharedHandle_t;
	s_handles.push_back( tex->m_pSharedHandle );
	memset( tex->m_pSharedHandle, 0, sizeof( *tex->m_pSharedHandle ) );
	tex->m_pSharedHandle->m_pContext = (__bridge void *)ctx;
	tex->m_pSharedHandle->m_nReserved = kMtlSharedHandleIOSurface;
	tex->m_pSharedHandle->m_texName = name;

	for ( int i = 0; i < 3; i++ )
	{
		MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:tex->m_width height:tex->m_height mipmapped:NO];
		sd.storageMode = MTLStorageModePrivate;
		sd.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
		tex->m_uiSnapshot[i] = [dev->m_device newTextureWithDescriptor:sd];
		// ToGL's shareable texture is an sRGB GL texture (A8R8G8B8 has an sRGB twin), decoded when the
		// sampler asks (D3DSAMP_SRGBTEXTURE, see CMtlTex::SampleTexture); Qt writes it without encoding.
		tex->m_uiSnapshotSRGB[i] = [tex->m_uiSnapshot[i] newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
	}
	tex->m_createdTime = Plat_FloatTime();
	MtlLog( "shareable UI texture %ux%u:IOSurface %u, GL rectangle texture %u\n", tex->m_width, tex->m_height, IOSurfaceGetID( tex->m_ioSurface ), name );
	return true;
}

void MtlDestroySharedTexture( CMtlTex *tex )
{
	if ( tex->m_pSharedHandle )
	{
		NSOpenGLContext *ctx = InteropContext();
		if ( ctx )
		{
			// Never hand the name back to GL: BlackMesaUI only compares a new texture name with its last
			// one, so a reused name would keep it rendering into the dead texture (ToGL's texture name
			// cache avoids reuse the same way). Respecify it to 1x1 to drop the IOSurface instead.
			CGLContextObj prev = CGLGetCurrentContext();
			CGLSetCurrentContext( [ctx CGLContextObj] );
			glBindTexture( GL_TEXTURE_RECTANGLE_ARB, tex->m_pSharedHandle->m_texName );
			glTexImage2D( GL_TEXTURE_RECTANGLE_ARB, 0, GL_RGBA8, 1, 1, 0, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, NULL );
			glBindTexture( GL_TEXTURE_RECTANGLE_ARB, 0 );
			glFlush();
			CGLSetCurrentContext( prev );
		}
		tex->m_pSharedHandle = nullptr;		// kept alive (see MtlCreateSharedTexture)
	}
	if ( tex->m_ioSurface )
	{
		CFRelease( tex->m_ioSurface );
		tex->m_ioSurface = nullptr;
	}
}

uint64 g_mtlUISnapshotWaitUs, g_mtlUISnapshots;	// mtl_stats: CPU time waiting for UI snapshots
uint64 g_mtlUISnapshotHitchUs;	// the same since the last present, for the hitch line

id<MTLTexture> MtlSnapshotSharedTexture( CMtlDevice *dev, CMtlTex *tex, bool srgb )
{
	if ( tex->m_uiSnapshotSerial == dev->m_frameSerial && tex->m_uiSnapshotSerial )
		return ( srgb ? tex->m_uiSnapshotSRGB : tex->m_uiSnapshot )[tex->m_uiSnapshotIndex];
	// One snapshot per frame, rotated over three so a frame still in flight keeps its copy: snapshot k+3 is
	// taken at least three frames after snapshot k, and at most three frames are in flight.
	tex->m_uiSnapshotIndex = ( tex->m_uiSnapshotIndex + 1 ) % 3;
	id<MTLTexture> dst = tex->m_uiSnapshot[tex->m_uiSnapshotIndex];
	if ( MtlUISnapshotOnQueue() )
	{
		// The copy goes into the upload command buffer, which is committed before the frame: the GPU
		// orders it, and the frame's encoders that sample it wait for the upload fence (the caller).
		// The render thread does not wait for it.
		[dev->UploadBlit() copyFromTexture:tex->m_tex toTexture:dst];
		dev->m_uploadBlitOps++;
	}
	else
	{
		id<MTLCommandBuffer> cb = [dev->m_uploadQueue commandBuffer];
		id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
		[blit copyFromTexture:tex->m_tex toTexture:dst];
		[blit endEncoding];
		const double tWait = Plat_FloatTime();
		[cb commit];
		[cb waitUntilCompleted];
		const uint64 waitUs = (uint64)( ( Plat_FloatTime() - tWait ) * 1e6 );
		g_mtlUISnapshotWaitUs += waitUs;
		g_mtlUISnapshotHitchUs += waitUs;
	}
	g_mtlUISnapshots++;
	tex->m_uiSnapshotSerial = dev->m_frameSerial;
	// What Qt left in the IOSurface, logged a few times after creation (and every second with mtl_debug):
	// tells "Qt drew nothing" from "drawn but not composited" when the menu shows no UI.
	static const double s_checkAt[] = { 2.0, 5.0, 10.0, 20.0 };
	const double age = Plat_FloatTime() - tex->m_createdTime;
	const bool bScheduledCheck = tex->m_uiChecks < ARRAYSIZE( s_checkAt ) && age >= s_checkAt[tex->m_uiChecks];
	if ( bScheduledCheck )
		tex->m_uiChecks++;
	if ( bScheduledCheck || mtl_debug.GetInt() )
	{
		// What Qt left in the IOSurface (alpha coverage), to tell "not drawn" from "drawn but not composited".
		IOSurfaceLock( tex->m_ioSurface, kIOSurfaceLockReadOnly, NULL );
		const uint8 *base = (const uint8 *)IOSurfaceGetBaseAddress( tex->m_ioSurface );
		const size_t pitch = IOSurfaceGetBytesPerRow( tex->m_ioSurface );
		uint nonZero = 0, firstRow = ~0u, lastRow = 0;
		for ( uint y = 0; y < tex->m_height; y += 4 )
			for ( uint x = 0; x < tex->m_width; x += 4 )
				if ( base[y * pitch + x * 4 + 3] )
				{
					nonZero++;
					firstRow = MIN( firstRow, y );
					lastRow = MAX( lastRow, y );
				}
		IOSurfaceUnlock( tex->m_ioSurface, kIOSurfaceLockReadOnly, NULL );
		static double s_last = 0;
		if ( bScheduledCheck || Plat_FloatTime() - s_last > 1.0 )
		{
			s_last = Plat_FloatTime();
			MtlLog( "UI IOSurface %u at %.0f s: %u of %u samples with alpha, rows %u..%u\n", IOSurfaceGetID( tex->m_ioSurface ), age, nonZero,
				( tex->m_width / 4 ) * ( tex->m_height / 4 ), firstRow, lastRow );
		}
	}
	return ( srgb ? tex->m_uiSnapshotSRGB : tex->m_uiSnapshot )[tex->m_uiSnapshotIndex];
}
