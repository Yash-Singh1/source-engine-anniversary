// Headless D3D9 device tests. Shaders are assembled directly from instruction tokens.
#define BOOL OBJC_TEST_BOOL
#import <Foundation/Foundation.h>
#undef BOOL
#include "togl/rendermechanism.h"
#include "tier0/icommandline.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks;
#define CHECK( expr ) do { ++checks; if ( !( expr ) ) { fprintf( stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr ); exit( 1 ); } } while ( 0 )
#define OK( call ) CHECK( ( call ) == S_OK )

// vs_2_0 dcl_position v0, mov oPos, v0
static const DWORD positionVS[] = { 0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
	0x02000001, 0xc00f0000, 0x90e40000, 0xffff };
// ps_2_0 mov oC0, c0
static const DWORD colorPS[] = { 0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff };
static const float tri[][4] = { { -1, -1, .5f, 1 }, { -1, 3, .5f, 1 }, { 3, -1, .5f, 1 } };

static void Pixel( IDirect3DSurface9 *rt, int x, int y, DWORD expected, int tolerance = 0 )
{
	D3DLOCKED_RECT lock;
	OK( rt->LockRect( &lock, nullptr, D3DLOCK_READONLY ) );
	const DWORD actual = ( (DWORD *)( (char *)lock.pBits + lock.Pitch * y ) )[x];
	OK( rt->UnlockRect() );
	for ( int i = 0; i < 32; i += 8 )
	{
		if ( abs( int( ( actual >> i ) & 255 ) - int( ( expected >> i ) & 255 ) ) > tolerance )
		{
			fprintf( stderr, "check %d pixel (%d,%d) got %08x expected %08x\n", checks, x, y, actual, expected );
			exit( 1 );
		}
	}
	++checks;
}

static void Test( IDirect3DDevice9 &d )
{
	IDirect3DSurface9 *rt;
	OK( d.GetRenderTarget( 0, &rt ) );
	IDirect3DVertexShader9 *vs;
	IDirect3DPixelShader9 *ps;
	IDirect3DVertexDeclaration9 *decl;
	const D3DVERTEXELEMENT9 elements[] = { { 0, 0, D3DDECLTYPE_FLOAT4, 0, D3DDECLUSAGE_POSITION, 0 }, D3DDECL_END() };
	OK( d.CreateVertexDeclaration( elements, &decl ) );
	OK( d.SetVertexDeclaration( decl ) );
	OK( d.CreateVertexShader( positionVS, &vs, "position", nullptr ) );
	OK( d.CreatePixelShader( colorPS, &ps, "color", nullptr ) );
	OK( d.SetVertexShader( vs ) );
	OK( d.SetPixelShader( ps ) );
	auto draw = [&] { OK( d.DrawPrimitiveUP( D3DPT_TRIANGLELIST, 1, tri, sizeof( tri[0] ) ) ); };
	auto state = [&]( D3DRENDERSTATETYPE s, DWORD v ) { OK( d.SetRenderState( s, v ) ); };
	state( D3DRS_CULLMODE, D3DCULL_NONE );
	const float red[] = { 1, 0, 0, 1 };
	OK( d.SetPixelShaderConstantF( 0, red, 1 ) );
	OK( d.Clear( 0, nullptr, 7, 0xff0000ff, 1, 0 ) );
	Pixel( rt, 4, 4, 0xff0000ff );
	draw();
	Pixel( rt, 4, 4, 0xffff0000 );
	OK( d.Clear( 0, nullptr, 7, 0xff0000ff, 1, 0 ) );
	state( D3DRS_STENCILENABLE, TRUE );
	state( D3DRS_STENCILPASS, D3DSTENCILOP_INCR );
	OK( d.SetPixelShader( nullptr ) );
	draw();
	Pixel( rt, 4, 4, 0xff0000ff );
	state( D3DRS_STENCILFUNC, D3DCMP_EQUAL );
	state( D3DRS_STENCILREF, 1 );
	state( D3DRS_STENCILPASS, D3DSTENCILOP_KEEP );
	state( D3DRS_ZFUNC, D3DCMP_EQUAL );
	OK( d.SetPixelShader( ps ) );
	draw();
	Pixel( rt, 4, 4, 0xffff0000 );
	state( D3DRS_ZENABLE, FALSE );
	state( D3DRS_STENCILENABLE, FALSE );
	// Store without resolving, end the pass by clearing a different surface, then read
	// the original through a standalone resolve. Reuse it for a learned resolve and a
	// partial clear to exercise MSAA load/store and the sRGB view across passes.
	IDirect3DSurface9 *ms, *ds;
	OK( d.GetDepthStencilSurface( &ds ) );
	OK( d.CreateRenderTarget( 17, 13, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_4_SAMPLES, 0, FALSE, &ms, nullptr ) );
	OK( d.SetRenderTarget( 0, ms ) );
	CHECK( d.Clear( 0, nullptr, 1, 0, 1, 0 ) == D3DERR_INVALIDCALL );
	OK( d.SetDepthStencilSurface( nullptr ) );
	CHECK( d.Clear( 0, nullptr, D3DCLEAR_STENCIL, 0, 1, 0 ) == D3DERR_INVALIDCALL );
	OK( d.Clear( 0, nullptr, 1, 0xff00ff00, 1, 0 ) );
	OK( d.SetRenderTarget( 0, rt ) );
	OK( d.Clear( 0, nullptr, 1, 0, 1, 0 ) );
	OK( d.StretchRect( ms, nullptr, rt, nullptr, D3DTEXF_NONE ) );
	Pixel( rt, 4, 4, 0xff00ff00 );
	OK( d.SetRenderTarget( 0, ms ) );
	D3DRECT corner = { 0, 0, 3, 3 };
	OK( d.Clear( 1, &corner, 1, 0xff0000ff, 1, 0 ) );
	OK( d.StretchRect( ms, nullptr, rt, nullptr, D3DTEXF_NONE ) );
	Pixel( rt, 1, 1, 0xff0000ff );
	Pixel( rt, 4, 4, 0xff00ff00 );
	const float gray[] = { .5f, .5f, .5f, 1 };
	OK( d.SetPixelShaderConstantF( 0, gray, 1 ) );
	draw();
	state( D3DRS_SRGBWRITEENABLE, TRUE );
	RECT scissor = { 0, 0, 3, 3 };
	OK( d.SetScissorRect( &scissor ) );
	state( D3DRS_SCISSORTESTENABLE, TRUE );
	draw();
	OK( d.StretchRect( ms, nullptr, rt, nullptr, D3DTEXF_NONE ) );
	Pixel( rt, 1, 1, 0xffbcbcbc, 1 );
	Pixel( rt, 4, 4, 0xff808080, 1 );
	state( D3DRS_SRGBWRITEENABLE, FALSE );
	state( D3DRS_SCISSORTESTENABLE, FALSE );
	OK( d.SetRenderTarget( 0, rt ) );
	OK( d.SetDepthStencilSurface( ds ) );
	ds->Release();
	ms->Release();
	rt->Release();
	decl->Release();
	vs->Release();
	ps->Release();
}

int main( int argc, char **argv )
{
	@autoreleasepool
	{
		CommandLine()->CreateCmdLine( argc, argv );
		IDirect3DDevice9Params params = {};
		auto &pp = params.m_presentationParameters;
		pp.BackBufferWidth = 17;
		pp.BackBufferHeight = 13;
		pp.BackBufferFormat = D3DFMT_A8R8G8B8;
		pp.EnableAutoDepthStencil = TRUE;
		pp.AutoDepthStencilFormat = D3DFMT_D24S8;
		pp.Windowed = TRUE;
		IDirect3DDevice9 d;
		OK( d.Create( &params ) );
		Test( d );
	}
	printf( "%s: %d checks passed\n", CommandLine()->FindParm( "-mtl_emulate_nonapple" ) ? "Mac2" : "native", checks );
}
