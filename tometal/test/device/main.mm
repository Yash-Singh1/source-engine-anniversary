// Headless D3D9 device tests.
#include "../../mtlinternal.h"
#include "tier0/icommandline.h"
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;
#define CHECK( expr ) do { ++checks; if ( !( expr ) ) { fprintf( stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr ); _Exit( 1 ); } } while ( 0 )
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
			++failures;
			break;
		}
	}
	++checks;
}

static DWORD Result( IDirect3DQuery9 *query )
{
	DWORD value = 0;
	HRESULT hr = query->GetData( &value, sizeof( value ), D3DGETDATA_FLUSH );
	for ( int i = 0; i < 10000 && hr == S_FALSE; ++i )
	{
		usleep( 100 );
		hr = query->GetData( &value, sizeof( value ), 0 );
	}
	OK( hr );
	return value;
}

static void Draws( IDirect3DDevice9 &d, IDirect3DSurface9 *rt )
{
	IDirect3DVertexBuffer9 *vb;
	IDirect3DIndexBuffer9 *ib;
	void *data;
	OK( d.CreateVertexBuffer( 80, D3DUSAGE_DYNAMIC, 0, D3DPOOL_DEFAULT, &vb, nullptr ) );
	OK( vb->Lock( 16, sizeof( tri ), &data, D3DLOCK_DISCARD ) );
	memcpy( data, tri, sizeof( tri ) );
	OK( vb->Unlock() );
	OK( d.SetStreamSource( 0, vb, 16, 16 ) );
	const uint32 indices[] = { 99, 1, 2, 3 };
	OK( d.CreateIndexBuffer( sizeof( indices ), D3DUSAGE_DYNAMIC, D3DFMT_INDEX32, D3DPOOL_DEFAULT, &ib, nullptr ) );
	OK( ib->Lock( 0, 0, &data, D3DLOCK_DISCARD ) );
	memcpy( data, indices, sizeof( indices ) );
	OK( ib->Unlock() );
	OK( d.SetIndices( ib ) );
	OK( d.Clear( 0, nullptr, 1, 0, 1, 0 ) );
	OK( d.DrawIndexedPrimitive( D3DPT_TRIANGLELIST, -1, 1, 3, 1, 1 ) );
	Pixel( rt, 4, 4, 0xffff0000 );
	CHECK( d.DrawIndexedPrimitive( D3DPT_TRIANGLELIST, 0, 0, 3, 3, 1 ) == D3DERR_INVALIDCALL );
	OK( d.DrawPrimitive( D3DPT_TRIANGLEFAN, 0, 1 ) );
	OK( vb->Lock( 64, 16, &data, D3DLOCK_NOOVERWRITE ) );
	const float point[] = { 2.f * 7 / 17 - 1, 1 - 2.f * 4 / 13, .5f, 1 };
	memcpy( data, point, 16 );
	OK( vb->Unlock() );
	OK( d.Clear( 0, nullptr, 1, 0, 1, 0 ) );
	OK( d.DrawPrimitive( D3DPT_POINTLIST, 3, 1 ) );
	Pixel( rt, 7, 4, 0xffff0000 );
	Pixel( rt, 6, 4, 0 );
	OK( d.DrawPrimitive( D3DPT_LINESTRIP, 0, 2 ) );
	OK( d.DrawPrimitive( D3DPT_LINELIST, 0, 1 ) );
	OK( d.SetRenderState( D3DRS_FILLMODE, D3DFILL_WIREFRAME ) );
	OK( d.Clear( 0, nullptr, 1, 0, 1, 0 ) );
	OK( d.DrawPrimitive( D3DPT_TRIANGLESTRIP, 0, 1 ) );
	Pixel( rt, 4, 4, 0 );
	OK( d.SetRenderState( D3DRS_FILLMODE, D3DFILL_POINT ) );
	OK( d.DrawPrimitive( D3DPT_TRIANGLELIST, 0, 1 ) );
	Pixel( rt, 4, 4, 0 );
	OK( d.SetRenderState( D3DRS_FILLMODE, D3DFILL_SOLID ) );
	const uint16 fan[] = { 0, 1, 2 };
	OK( d.DrawIndexedPrimitiveUP( D3DPT_TRIANGLEFAN, 0, 3, 1, fan, D3DFMT_INDEX16, tri, 16 ) );
	Pixel( rt, 4, 4, 0xffff0000 );
	ib->Release();
	vb->Release();

	IDirect3DQuery9 *visibility, *event;
	OK( d.CreateQuery( D3DQUERYTYPE_OCCLUSION, nullptr ) );
	OK( d.CreateQuery( D3DQUERYTYPE_OCCLUSION, &visibility ) );
	OK( d.CreateQuery( D3DQUERYTYPE_EVENT, &event ) );
	CHECK( event->Issue( D3DISSUE_BEGIN ) == D3DERR_INVALIDCALL );
	OK( visibility->Issue( D3DISSUE_BEGIN ) );
	OK( visibility->Issue( D3DISSUE_END ) );
	CHECK( Result( visibility ) == 0 );
	const RECT scissor = { 2, 3, 7, 8 };
	OK( d.SetScissorRect( &scissor ) );
	OK( d.SetRenderState( D3DRS_SCISSORTESTENABLE, TRUE ) );
	OK( visibility->Issue( D3DISSUE_BEGIN ) );
	OK( d.DrawPrimitiveUP( D3DPT_TRIANGLELIST, 1, tri, 16 ) );
	OK( visibility->Issue( D3DISSUE_END ) );
	OK( event->Issue( D3DISSUE_END ) );
	CHECK( Result( event ) == TRUE );
	CHECK( Result( visibility ) == 25 );
	CHECK( Result( visibility ) == 25 );
	// Count a draw without colour writes. The next colour draw must switch
	// back to the original attachment and preserve pixels outside its box.
	OK( d.SetRenderState( D3DRS_COLORWRITEENABLE, 0 ) );
	OK( visibility->Issue( D3DISSUE_BEGIN ) );
	OK( d.DrawPrimitiveUP( D3DPT_TRIANGLELIST, 1, tri, 16 ) );
	OK( visibility->Issue( D3DISSUE_END ) );
	OK( d.SetRenderState( D3DRS_COLORWRITEENABLE, 15 ) );
	const float green[] = { 0, 1, 0, 1 };
	OK( d.SetPixelShaderConstantF( 0, green, 1 ) );
	OK( d.DrawPrimitiveUP( D3DPT_TRIANGLELIST, 1, tri, 16 ) );
	CHECK( Result( visibility ) == 25 );
	Pixel( rt, 4, 4, 0xff00ff00 );
	Pixel( rt, 10, 4, 0xffff0000 );
	const float redAgain[] = { 1, 0, 0, 1 };
	OK( d.SetPixelShaderConstantF( 0, redAgain, 1 ) );
	// Keep a query open until its original visibility buffer cycles back into use.
	OK( d.Present( nullptr, nullptr, nullptr, nullptr ) );
	OK( visibility->Issue( D3DISSUE_BEGIN ) );
	for ( int i = 0; i < 5; ++i )
	{
		if ( i == 4 )
		{
			const RECT smaller = { 2, 3, 4, 5 };
			OK( d.SetScissorRect( &smaller ) );
		}
		OK( d.DrawPrimitiveUP( D3DPT_TRIANGLELIST, 1, tri, 16 ) );
		OK( d.Present( nullptr, nullptr, nullptr, nullptr ) );
	}
	OK( visibility->Issue( D3DISSUE_END ) );
	CHECK( Result( visibility ) == 104 );
	OK( d.SetRenderState( D3DRS_SCISSORTESTENABLE, FALSE ) );
	event->Release();
	visibility->Release();
}

static void Streams( IDirect3DDevice9 &d, IDirect3DSurface9 *rt )
{
	const DWORD vsCode[] = { 0xfffe0300, 0x0200001f, 0x80000000, 0x900f0000,
		0x0200001f, 0x8000000a, 0x900f0001, 0x0200001f, 0x80000000, 0xe00f0002, 0x0200001f, 0x8000000a, 0xe00f0000,
		0x02000001, 0xe00f0002, 0x90e40000, 0x02000001, 0xe00f0000, 0x90e40001, 0xffff };
	const DWORD psCode[] = { 0xffff0300, 0x0200001f, 0x8000000a, 0x900f0000, 0x02000001, 0x800f0800, 0x90e40000, 0xffff };
	IDirect3DVertexShader9 *vs;
	IDirect3DPixelShader9 *ps;
	OK( d.CreateVertexShader( vsCode, &vs, "streams", nullptr ) );
	OK( d.CreatePixelShader( psCode, &ps, "pass", nullptr ) );
	OK( d.SetVertexShader( vs ) );
	OK( d.SetPixelShader( ps ) );
	auto draw = [&] { OK( d.DrawPrimitiveUP( D3DPT_TRIANGLELIST, 1, tri, 16 ) ); };
	draw();
	Pixel( rt, 4, 4, 0xff000000 );
	IDirect3DVertexBuffer9 *vb;
	OK( d.CreateVertexBuffer( 24, D3DUSAGE_DYNAMIC, 0, D3DPOOL_DEFAULT, &vb, nullptr ) );
	OK( d.SetStreamSource( 1, vb, 4, 0 ) );
	const struct { BYTE type; DWORD lo, hi, color; } cases[] = {
		{ D3DDECLTYPE_FLOAT4, 0, 0, 0 },
		{ D3DDECLTYPE_D3DCOLOR, 0x80402010, 0, 0x80102040 },
		{ D3DDECLTYPE_UBYTE4, 0x01020001, 0, 0xffff00ff },
		{ D3DDECLTYPE_UBYTE4N, 0x80402010, 0, 0x80102040 },
		{ D3DDECLTYPE_DEC3N, 0x1ff803ff, 0, 0xff0000ff },
		{ D3DDECLTYPE_FLOAT16_4, 0x38003c00, 0x3c000000, 0xffff8000 }
	};
	for ( auto &c : cases )
	{
		void *data;
		OK( vb->Lock( 0, 0, &data, D3DLOCK_DISCARD ) );
		memset( data, 0, 24 );
		( (DWORD *)data )[2] = c.lo;
		( (DWORD *)data )[3] = c.hi;
		OK( vb->Unlock() );
		const D3DVERTEXELEMENT9 elements[] = { { 0, 0, D3DDECLTYPE_FLOAT4, 0, D3DDECLUSAGE_POSITION, 0 },
			{ 1, 4, c.type, 0, D3DDECLUSAGE_COLOR, 0 }, D3DDECL_END() };
		IDirect3DVertexDeclaration9 *decl;
		OK( d.CreateVertexDeclaration( elements, &decl ) );
		OK( d.SetVertexDeclaration( decl ) );
		draw();
		Pixel( rt, 5, 4, c.color, 1 );
		decl->Release();
	}
	OK( d.SetStreamSource( 1, nullptr, 0, 0 ) );
	vb->Release();
	vs->Release();
	ps->Release();
}

static void Sampling( IDirect3DDevice9 &d, IDirect3DSurface9 *rt )
{
	// ps_3_0 dcl_2d s0, texld r0,c0,s0, mov oC0,r0
	const DWORD sampleCode[] = { 0xffff0300, 0x0200001f, 0x90000000, 0xa00f0800, 0x03000042, 0x800f0000,
		0xa0e40000, 0xa0e40800, 0x02000001, 0x800f0800, 0x80e40000, 0xffff };
	IDirect3DPixelShader9 *sample;
	OK( d.CreatePixelShader( sampleCode, &sample, "sample", nullptr ) );
	OK( d.SetPixelShader( sample ) );
	auto draw = [&] { OK( d.DrawPrimitiveUP( D3DPT_TRIANGLELIST, 1, tri, 16 ) ); };
	const float center[] = { .5f, .5f, .5f, 1 };
	OK( d.SetPixelShaderConstantF( 0, center, 1 ) );
	const struct { D3DFORMAT format; DWORD data, expected; } formats[] = {
		{ D3DFMT_A8, 0x77, 0x77000000 }, { D3DFMT_L8, 0x44, 0xff444444 },
		{ D3DFMT_A8L8, 0x9955, 0x99555555 }, { D3DFMT_X8R8G8B8, 0x00112233, 0xff112233 },
		{ D3DFMT_R5G6B5, 0xf800, 0xffff0000 }, { D3DFMT_A1R5G5B5, 0x83e0, 0xff00ff00 },
		{ D3DFMT_X1R5G5B5, 0x7c00, 0xffff0000 }, { D3DFMT_A4R4G4B4, 0x9123, 0x99112233 },
		{ D3DFMT_Q8W8V8U8, 0x7f00807f, 0xffff0000 }, { D3DFMT_V8U8, 0x7f81, 0xff00ff00 },
		{ D3DFMT_A2R10G10B10, 0xfff00000, 0xffff0000 }, { D3DFMT_A2B10G10R10, 0xc00003ff, 0xffff0000 },
		{ D3DFMT_DXT1, 0, 0 }
	};
	for ( const auto &f : formats )
	{
		const uint n = f.format == D3DFMT_DXT1 ? 4 : 1;
		IDirect3DTexture9 *tex;
		OK( d.CreateTexture( n, n, 1, 0, f.format, D3DPOOL_MANAGED, &tex, nullptr ) );
		D3DLOCKED_RECT l;
		OK( tex->LockRect( 0, &l, nullptr, 0 ) );
		memcpy( l.pBits, &f.data, MIN( 4, l.Pitch ) );
		if ( f.format == D3DFMT_DXT1 )
			( (DWORD *)l.pBits )[1] = 0xffffffff; // c0 <= c1, all pixels select transparent black
		OK( tex->UnlockRect( 0 ) );
		OK( d.SetTexture( 0, tex ) );
		draw();
		Pixel( rt, 4, 4, f.expected, 1 );
		if ( f.format == D3DFMT_A8L8 || f.format == D3DFMT_DXT1 || f.format == D3DFMT_X8R8G8B8 )
		{
			OK( d.SetSamplerState( 0, D3DSAMP_SRGBTEXTURE, TRUE ) );
			draw();
			// The X8 view must decode RGB and still swizzle alpha to one.
			const DWORD decoded = f.format == D3DFMT_X8R8G8B8 ? 0xff010408 :
				( f.format == D3DFMT_A8L8 ? 0x99171717 : 0 );
			Pixel( rt, 4, 4, decoded, 1 );
			OK( d.SetSamplerState( 0, D3DSAMP_SRGBTEXTURE, FALSE ) );
		}
		OK( d.SetTexture( 0, nullptr ) );
		tex->Release();
	}

	IDirect3DTexture9 *depth;
	IDirect3DSurface9 *shadow, *original;
	OK( d.GetDepthStencilSurface( &original ) );
	OK( d.CreateTexture( 17, 13, 1, D3DUSAGE_DEPTHSTENCIL, D3DFMT_D24S8, D3DPOOL_DEFAULT, &depth, nullptr ) );
	OK( depth->GetSurfaceLevel( 0, &shadow ) );
	for ( int i = 0; i < 2; ++i )
	{
		OK( d.SetDepthStencilSurface( shadow ) );
		OK( d.Clear( 0, nullptr, 6, 0, i ? .75f : .25f, 3 ) );
		OK( d.SetDepthStencilSurface( original ) );
		OK( d.SetTexture( 0, depth ) );
		draw();
		Pixel( rt, 4, 4, i ? 0xffffffff : 0 );
		OK( d.SetTexture( 0, nullptr ) );
	}
	original->Release();
	shadow->Release();
	depth->Release();

	// Linear filtering at the seam of two faces with constant, different colours.
	const DWORD cubeCode[] = { 0xffff0300, 0x0200001f, 0x98000000, 0xa00f0800, 0x03000042, 0x800f0000,
		0xa0e40000, 0xa0e40800, 0x02000001, 0x800f0800, 0x80e40000, 0xffff };
	IDirect3DCubeTexture9 *cube;
	IDirect3DPixelShader9 *cubePS;
	OK( d.CreateCubeTexture( 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &cube, nullptr ) );
	for ( int i = 0; i < 6; ++i )
	{
		D3DLOCKED_RECT l;
		OK( cube->LockRect( (D3DCUBEMAP_FACES)i, 0, &l, nullptr, 0 ) );
		for ( int j = 0; j < 16; ++j )
			( (DWORD *)l.pBits )[j] = i ? 0xff0000ff : 0xffff0000;
		OK( cube->UnlockRect( (D3DCUBEMAP_FACES)i, 0 ) );
	}
	OK( d.CreatePixelShader( cubeCode, &cubePS, "cube", nullptr ) );
	OK( d.SetPixelShader( cubePS ) );
	OK( d.SetTexture( 0, cube ) );
	const float seam[] = { 1, 0, 1, 0 };
	OK( d.SetPixelShaderConstantF( 0, seam, 1 ) );
	OK( d.SetSamplerState( 0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR ) );
	OK( d.SetSamplerState( 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR ) );
	draw();
	Pixel( rt, 4, 4, 0xff800080, 1 );
	OK( d.SetTexture( 0, nullptr ) );
	OK( d.SetSamplerState( 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT ) );
	OK( d.SetSamplerState( 0, D3DSAMP_MINFILTER, D3DTEXF_POINT ) );
	OK( d.SetPixelShader( sample ) );
	OK( d.SetPixelShaderConstantF( 0, center, 1 ) );
	cubePS->Release();
	cube->Release();

	IDirect3DTexture9 *texture;
	OK( d.CreateTexture( 2, 2, 2, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, nullptr ) );
	for ( int i = 0; i < 2; ++i )
	{
		D3DLOCKED_RECT l;
		OK( texture->LockRect( i, &l, nullptr, 0 ) );
		for ( int j = 0; j < ( i ? 1 : 4 ); ++j )
			( (DWORD *)l.pBits )[j] = i ? 0xff00ff00 : 0xff808080;
		OK( texture->UnlockRect( i ) );
	}
	OK( d.SetTexture( 0, texture ) );
	OK( d.SetSamplerState( 0, D3DSAMP_SRGBTEXTURE, TRUE ) );
	draw();
	Pixel( rt, 4, 4, 0xff373737, 1 );
	OK( d.SetSamplerState( 0, D3DSAMP_SRGBTEXTURE, FALSE ) );
	draw();
	Pixel( rt, 4, 4, 0xff808080 );
	OK( d.SetSamplerState( 0, D3DSAMP_MAXMIPLEVEL, 1 ) );
	OK( d.SetSamplerState( 0, D3DSAMP_MIPFILTER, D3DTEXF_POINT ) );
	draw();
	Pixel( rt, 4, 4, 0xff00ff00 );
	OK( d.SetSamplerState( 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE ) );
	draw();
	Pixel( rt, 4, 4, 0xff00ff00 );
	OK( d.SetSamplerState( 0, D3DSAMP_MAXMIPLEVEL, 0 ) );
	OK( d.SetSamplerState( 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE ) );
	const float outside[] = { -1.5f, .5f, 0, 0 };
	OK( d.SetPixelShaderConstantF( 0, outside, 1 ) );
	OK( d.SetSamplerState( 0, D3DSAMP_BORDERCOLOR, 0xffffffff ) );
	for ( int mode = D3DTADDRESS_WRAP; mode <= D3DTADDRESS_MIRRORONCE; ++mode )
	{
		OK( d.SetSamplerState( 0, D3DSAMP_ADDRESSU, mode ) );
		draw();
		Pixel( rt, 4, 4, mode == D3DTADDRESS_BORDER ? 0xffffffff : 0xff808080 );
	}
	OK( d.SetSamplerState( 0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP ) );
	OK( d.SetSamplerState( 0, D3DSAMP_MINFILTER, D3DTEXF_ANISOTROPIC ) );
	OK( d.SetSamplerState( 0, D3DSAMP_MAXANISOTROPY, 8 ) );
	draw();
	Pixel( rt, 4, 4, 0xff808080 );
	OK( d.SetTexture( 0, nullptr ) );

	// vs_3_0 fetch from the last vertex sampler at explicit level zero.
	const DWORD vtex[] = { 0xfffe0300, 0x0200001f, 0x80000000, 0x900f0000,
		0x0200001f, 0x80000000, 0xe00f0002, 0x0200001f, 0x8000000a, 0xe00f0000,
		0x0200001f, 0x90000000, 0xa00f0803, 0x02000001, 0xe00f0002, 0x90e40000,
		0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40803, 0x02000001, 0xe00f0000, 0x80e40000, 0xffff };
	const DWORD copy[] = { 0xffff0300, 0x0200001f, 0x8000000a, 0x900f0000, 0x02000001, 0x800f0800, 0x90e40000, 0xffff };
	IDirect3DVertexShader9 *vs;
	IDirect3DPixelShader9 *ps;
	OK( d.CreateVertexShader( vtex, &vs, "vertex-fetch", nullptr ) );
	OK( d.CreatePixelShader( copy, &ps, "copy", nullptr ) );
	OK( d.SetVertexShader( vs ) );
	OK( d.SetPixelShader( ps ) );
	OK( d.SetVertexShaderConstantF( 0, outside, 1 ) );
	OK( d.SetTexture( D3DVERTEXTEXTURESAMPLER0 + 3, texture ) );
	OK( d.SetSamplerState( D3DVERTEXTEXTURESAMPLER0 + 3, D3DSAMP_SRGBTEXTURE, TRUE ) );
	draw();
	Pixel( rt, 4, 4, 0xff373737, 1 );
	OK( d.SetTexture( D3DVERTEXTEXTURESAMPLER0 + 3, nullptr ) );
	vs->Release();
	ps->Release();
	sample->Release();
	texture->Release();
}

static void Stencil( IDirect3DDevice9 &d, IDirect3DSurface9 *rt, IDirect3DPixelShader9 *ps )
{
	auto draw = [&]( bool reverse ) {
		const uint16 indices[] = { 0, 2, 1 };
		if ( reverse )
			OK( d.DrawIndexedPrimitiveUP( D3DPT_TRIANGLELIST, 0, 3, 1, indices, D3DFMT_INDEX16, tri, 16 ) );
		else
			OK( d.DrawPrimitiveUP( D3DPT_TRIANGLELIST, 1, tri, 16 ) );
	};
	auto state = [&]( D3DRENDERSTATETYPE s, DWORD v ) { OK( d.SetRenderState( s, v ) ); };
	state( D3DRS_STENCILENABLE, TRUE );
	state( D3DRS_ZENABLE, FALSE );
	auto verify = [&]( DWORD value ) {
		state( D3DRS_STENCILREF, value );
		state( D3DRS_STENCILFUNC, D3DCMP_EQUAL );
		state( D3DRS_STENCILPASS, D3DSTENCILOP_KEEP );
		OK( d.SetPixelShader( ps ) );
		draw( false );
		Pixel( rt, 4, 4, 0xffff0000 );
	};
	const struct { DWORD op, initial, expected; } ops[] = {
		{ D3DSTENCILOP_KEEP, 7, 7 }, { D3DSTENCILOP_ZERO, 6, 0 }, { D3DSTENCILOP_REPLACE, 5, 17 },
		{ D3DSTENCILOP_INCRSAT, 255, 255 }, { D3DSTENCILOP_DECRSAT, 0, 0 }, { D3DSTENCILOP_INVERT, 3, 252 },
		{ D3DSTENCILOP_INCR, 255, 0 }, { D3DSTENCILOP_DECR, 0, 255 }
	};
	for ( const auto &op : ops )
	{
		OK( d.Clear( 0, nullptr, 7, 0, 1, op.initial ) );
		state( D3DRS_STENCILREF, 17 );
		state( D3DRS_STENCILFUNC, D3DCMP_ALWAYS );
		state( D3DRS_STENCILPASS, op.op );
		OK( d.SetPixelShader( nullptr ) );
		draw( false );
		verify( op.expected );
	}
	// Both faces compare against the masked nibble. Only the clockwise one
	// increments and the reverse face zeros it, preserving the high nibble.
	for ( int reverse = 0; reverse < 2; ++reverse )
	{
		OK( d.Clear( 0, nullptr, 7, 0, 1, 0xa4 ) );
		state( D3DRS_TWOSIDEDSTENCILMODE, TRUE );
		state( D3DRS_STENCILWRITEMASK, 15 );
		state( D3DRS_STENCILMASK, 15 );
		state( D3DRS_STENCILREF, 0x34 );
		state( D3DRS_STENCILPASS, D3DSTENCILOP_INCR );
		state( D3DRS_CCW_STENCILFUNC, D3DCMP_NEVER );
		state( D3DRS_CCW_STENCILFAIL, D3DSTENCILOP_ZERO );
		OK( d.SetPixelShader( nullptr ) );
		draw( reverse );
		state( D3DRS_TWOSIDEDSTENCILMODE, FALSE );
		state( D3DRS_STENCILWRITEMASK, 255 );
		state( D3DRS_STENCILMASK, 255 );
		verify( reverse ? 0xa0 : 0xa5 );
	}
	// Parent stencil -> aperture -> child -> masked depth clear -> parent.
	OK( d.Clear( 0, nullptr, 7, 0, .75f, 0 ) );
	state( D3DRS_STENCILREF, 0 );
	state( D3DRS_STENCILPASS, D3DSTENCILOP_INCR );
	state( D3DRS_ZENABLE, TRUE );
	state( D3DRS_ZFUNC, D3DCMP_LESS );
	OK( d.SetPixelShader( nullptr ) );
	draw( false );
	state( D3DRS_STENCILREF, 1 );
	state( D3DRS_STENCILPASS, D3DSTENCILOP_KEEP );
	state( D3DRS_STENCILZFAIL, D3DSTENCILOP_INCR );
	draw( false );
	state( D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP );
	state( D3DRS_STENCILREF, 2 );
	state( D3DRS_ZFUNC, D3DCMP_ALWAYS );
	const D3DVIEWPORT9 far = { 0, 0, 17, 13, 1, 1 };
	OK( d.SetViewport( &far ) );
	draw( false );
	OK( d.SetRenderTarget( 0, rt ) );
	state( D3DRS_STENCILPASS, D3DSTENCILOP_DECR );
	state( D3DRS_ZWRITEENABLE, FALSE );
	draw( false );
	state( D3DRS_STENCILREF, 1 );
	draw( false );
	state( D3DRS_ZFUNC, D3DCMP_LESS );
	verify( 0 );
	state( D3DRS_STENCILENABLE, FALSE );
	state( D3DRS_ZENABLE, FALSE );
	state( D3DRS_ZWRITEENABLE, TRUE );
}

static void Blend( IDirect3DDevice9 &d, IDirect3DSurface9 *rt, IDirect3DPixelShader9 *ps )
{
	auto state = [&]( D3DRENDERSTATETYPE s, DWORD v ) { OK( d.SetRenderState( s, v ) ); };
	auto draw = [&] { OK( d.DrawPrimitiveUP( D3DPT_TRIANGLELIST, 1, tri, sizeof( tri[0] ) ) ); };
	const float src[] = { .75f, .25f, .5f, .5f };
	OK( d.SetPixelShaderConstantF( 0, src, 1 ) );
	state( D3DRS_ALPHABLENDENABLE, TRUE );
	state( D3DRS_BLENDOP, D3DBLENDOP_ADD );
	state( D3DRS_DESTBLEND, D3DBLEND_ZERO );
	state( D3DRS_BLENDFACTOR, 0x4080c0ff );
	const float factors[][4] = {
		{ 0, 0, 0, 0 }, { 1, 1, 1, 1 }, { .75, .25, .5, .5 }, { .25, .75, .5, .5 },
		{ .5, .5, .5, .5 }, { .5, .5, .5, .5 }, { .75, .75, .75, .75 }, { .25, .25, .25, .25 },
		{ .25, .5, .75, .75 }, { .75, .5, .25, .25 }, { .25, .25, .25, 1 },
		{ .5, .5, .5, .5 }, { .5, .5, .5, .5 }, { .5, .75, 1, .25 }, { .5, .25, 0, .75 }
	};
	const float dst[] = { .25f, .5f, .75f, .75f };
	for ( int f = 1; f <= 15; ++f )
	{
		state( D3DRS_SRCBLEND, f );
		OK( d.Clear( 0, nullptr, 1, 0xbf4080bf, 1, 0 ) );
		draw();
		DWORD expected = 0;
		for ( int c = 0; c < 4; ++c )
		{
			const float v = src[c] * factors[f-1][c] + ( ( f == 12 || f == 13 ) ? dst[c] * .5f : 0 );
			expected |= DWORD( 255 * v + .5f ) << ( c == 3 ? 24 : 16 - c * 8 );
		}
		Pixel( rt, 4, 4, expected, 2 );
	}
	state( D3DRS_SRCBLEND, D3DBLEND_ONE );
	state( D3DRS_DESTBLEND, D3DBLEND_ONE );
	const DWORD expected[] = { 0xffffbfff, 0x00800000, 0x40004040, 0x80404080, 0xbfbf80bf };
	for ( int op = 1; op <= 5; ++op )
	{
		state( D3DRS_BLENDOP, op );
		OK( d.Clear( 0, nullptr, 1, 0xbf4080bf, 1, 0 ) );
		draw();
		Pixel( rt, 4, 4, expected[op-1], 2 );
	}
	state( D3DRS_ALPHABLENDENABLE, FALSE );
	state( D3DRS_BLENDOP, D3DBLENDOP_ADD );
	const DWORD outputs[] = { 0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0x02000001, 0x800f0801, 0xa0e40000, 0xffff };
	IDirect3DPixelShader9 *mrt;
	IDirect3DSurface9 *other;
	OK( d.CreatePixelShader( outputs, &mrt, "mrt", nullptr ) );
	OK( d.CreateRenderTarget( 17, 13, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, TRUE, &other, nullptr ) );
	OK( d.SetRenderTarget( 1, other ) );
	OK( d.SetPixelShader( mrt ) );
	state( D3DRS_COLORWRITEENABLE, 1 );
	state( D3DRS_COLORWRITEENABLE1, 10 );
	OK( d.Clear( 0, nullptr, 1, 0, 1, 0 ) );
	draw();
	Pixel( rt, 4, 4, 0x00bf0000, 1 );
	Pixel( other, 4, 4, 0x80004000, 1 );
	OK( d.SetRenderTarget( 1, nullptr ) );
	OK( d.SetPixelShader( ps ) );
	state( D3DRS_COLORWRITEENABLE, 15 );
	state( D3DRS_COLORWRITEENABLE1, 15 );
	mrt->Release();
	other->Release();
}

static void Registers( IDirect3DDevice9 &d, IDirect3DSurface9 *rt )
{
	// In each stage b15 guards a loop over i15.x. The VS starts with c0, the
	// PS starts with interpolated COLOR0. Each iteration adds the stage's c0.
	const DWORD vsCode[] = { 0xfffe0300, 0x0200001f, 0x80000000, 0x900f0000,
		0x0200001f, 0x80000000, 0xe00f0002, 0x0200001f, 0x8000000a, 0xe00f0000,
		0x02000001, 0xe00f0002, 0x90e40000, 0x02000001, 0x800f0000, 0xa0e40000,
		0x01000028, 0xe0e4080f, 0x0200001b, 0xf0e40800, 0xf0e4000f,
		0x03000002, 0x800f0000, 0x80e40000, 0xa0e40000, 0x0000001d, 0x0000002b,
		0x02000001, 0xe00f0000, 0x80e40000, 0xffff };
	const DWORD psCode[] = { 0xffff0300, 0x0200001f, 0x8000000a, 0x900f0000,
		0x02000001, 0x800f0000, 0x90e40000, 0x01000028, 0xe0e4080f, 0x0200001b, 0xf0e40800, 0xf0e4000f,
		0x03000002, 0x800f0000, 0x80e40000, 0xa0e40000, 0x0000001d, 0x0000002b,
		0x02000001, 0x800f0800, 0x80e40000, 0xffff };
	IDirect3DVertexShader9 *vs;
	IDirect3DPixelShader9 *ps;
	OK( d.CreateVertexShader( vsCode, &vs, "registers", nullptr ) );
	OK( d.CreatePixelShader( psCode, &ps, "registers", nullptr ) );
	OK( d.SetVertexShader( vs ) );
	OK( d.SetPixelShader( ps ) );
	const float red[] = { .125f, 0, 0, 0 }, green[] = { 0, .25f, 0, 0 };
	OK( d.SetVertexShaderConstantF( 0, red, 1 ) );
	OK( d.SetPixelShaderConstantF( 0, green, 1 ) );
	int loops[16][4] = {};
	loops[15][0] = 2;
	loops[15][2] = 1;
	OK( d.SetVertexShaderConstantI( 0, &loops[0][0], 16 ) );
	loops[15][0] = 3;
	OK( d.SetPixelShaderConstantI( 0, &loops[0][0], 16 ) );
	BOOL enabled[16] = {};
	for ( int mask = 0; mask < 4; ++mask )
	{
		enabled[15] = mask & 1;
		OK( d.SetVertexShaderConstantB( 0, enabled, 16 ) );
		enabled[15] = ( mask >> 1 ) & 1;
		OK( d.SetPixelShaderConstantB( 0, enabled, 16 ) );
		OK( d.DrawPrimitiveUP( D3DPT_TRIANGLELIST, 1, tri, 16 ) );
		Pixel( rt, 4, 4, ( mask & 1 ? 0x00600000 : 0x00200000 ) | ( mask & 2 ? 0x0000bf00 : 0 ), 1 );
	}
	vs->Release();
	ps->Release();
}

static void Resources( IDirect3DDevice9 &d, IDirect3DSurface9 *rt )
{
	IDirect3DTexture9 *src, *dst;
	const D3DFORMAT fmt = D3DFMT_A8R8G8B8;
	OK( d.CreateTexture( 17, 13, 1, 0, fmt, D3DPOOL_SYSTEMMEM, &src, nullptr ) );
	OK( d.CreateTexture( 17, 13, 1, D3DUSAGE_DYNAMIC, fmt, D3DPOOL_DEFAULT, &dst, nullptr ) );
	D3DLOCKED_RECT l;
	OK( src->LockRect( 0, &l, nullptr, 0 ) );
	CHECK( l.Pitch >= 17*4 );
	for ( int i = 0; i < 13; ++i )
		memset( (char *)l.pBits + l.Pitch * i, i, 17*4 );
	CHECK( src->LockRect( 0, &l, nullptr, 0 ) == D3DERR_INVALIDCALL );
	OK( src->UnlockRect( 0 ) );
	CHECK( src->UnlockRect( 0 ) == D3DERR_INVALIDCALL );
	const RECT r = { 3, 2, 6, 5 };
	OK( src->LockRect( 0, &l, &r, 0 ) );
	*(DWORD *)l.pBits = 0x88cceeaa;
	OK( src->UnlockRect( 0 ) );
	OK( d.UpdateTexture( src, dst ) );
	IDirect3DSurface9 *s, *t;
	OK( src->GetSurfaceLevel( 0, &s ) );
	OK( dst->GetSurfaceLevel( 0, &t ) );
	Pixel( t, 3, 2, 0x88cceeaa );
	Pixel( t, 2, 2, 0x02020202 );
	const POINT pt = { 7, 1 };
	OK( d.UpdateSurface( s, &r, t, &pt ) );
	Pixel( t, 7, 1, 0x88cceeaa );
	CHECK( d.UpdateSurface( t, nullptr, s, nullptr ) == D3DERR_INVALIDCALL );
	CHECK( dst->LockRect( 0, &l, &r, D3DLOCK_DISCARD ) == D3DERR_INVALIDCALL );
	CHECK( dst->LockRect( 1, &l, nullptr, 0 ) == D3DERR_INVALIDCALL );
	OK( d.Clear( 0, nullptr, 1, 0xff654321, 1, 0 ) );
	OK( d.GetRenderTargetData( rt, s ) );
	Pixel( s, 8, 7, 0xff654321 );
	CHECK( d.GetRenderTargetData( rt, t ) == D3DERR_INVALIDCALL );
	// A deferred backbuffer clear survives unrelated offscreen work.
	// Reading it while the other surface is still bound must flush both.
	IDirect3DSurface9 *offscreen, *savedDepth;
	OK( d.GetDepthStencilSurface( &savedDepth ) );
	OK( d.CreateRenderTarget( 8, 8, fmt, D3DMULTISAMPLE_NONE, 0, TRUE, &offscreen, nullptr ) );
	OK( d.Clear( 0, nullptr, 7, 0xff985432, .5f, 7 ) );
	OK( d.SetRenderTarget( 0, offscreen ) );
	OK( d.SetDepthStencilSurface( nullptr ) );
	OK( d.Clear( 0, nullptr, 1, 0xff224466, 1, 0 ) );
	OK( d.GetRenderTargetData( rt, s ) );
	Pixel( s, 8, 7, 0xff985432 );
	Pixel( offscreen, 4, 4, 0xff224466 );
	OK( d.SetRenderTarget( 0, rt ) );
	OK( d.SetDepthStencilSurface( savedDepth ) );
	// A scaled copy uses a render encoder even when its destination
	// is not bound. It must land after the deferred clear.
	OK( d.Clear( 0, nullptr, 7, 0xff985432, 1, 0 ) );
	OK( d.SetRenderTarget( 0, offscreen ) );
	OK( d.SetDepthStencilSurface( nullptr ) );
	const RECT corner = { 0, 0, 2, 2 };
	OK( d.StretchRect( offscreen, nullptr, rt, &corner, D3DTEXF_POINT ) );
	Pixel( rt, 1, 1, 0xff224466 );
	Pixel( rt, 2, 2, 0xff985432 );
	OK( d.SetRenderTarget( 0, rt ) );
	OK( d.SetDepthStencilSurface( savedDepth ) );
	savedDepth->Release();
	offscreen->Release();
	OK( d.StretchRect( t, &r, rt, &r, D3DTEXF_NONE ) );
	Pixel( rt, 3, 2, 0x88cceeaa );
	Pixel( rt, 2, 2, 0xff985432 );
	const RECT texel = { 3, 2, 4, 3 };
	OK( d.StretchRect( t, &texel, rt, nullptr, D3DTEXF_POINT ) );
	Pixel( rt, 15, 10, 0x88cceeaa );
	CHECK( d.StretchRect( t, nullptr, t, nullptr, D3DTEXF_LINEAR ) == D3DERR_INVALIDCALL );
	const RECT invalid = { -1, 1, 5, 5 };
	CHECK( d.StretchRect( t, &invalid, rt, nullptr, D3DTEXF_POINT ) == D3DERR_INVALIDCALL );
	src->Release();
	dst->Release();
	Pixel( t, 7, 1, 0x88cceeaa );
	s->Release();
	t->Release();

	// Only level zero is visible to callers when the GPU generates the mip chain.
	OK( d.CreateTexture( 8, 8, 0, D3DUSAGE_AUTOGENMIPMAP, fmt, D3DPOOL_DEFAULT, &dst, nullptr ) );
	CHECK( dst->GetLevelCount() == 1 );
	D3DSURFACE_DESC desc;
	CHECK( dst->GetLevelDesc( 1, &desc ) == D3DERR_INVALIDCALL );
	CHECK( dst->GetSurfaceLevel( 1, &t ) == D3DERR_INVALIDCALL );
	CHECK( dst->LockRect( 1, &l, nullptr, 0 ) == D3DERR_INVALIDCALL );
	OK( dst->LockRect( 0, &l, nullptr, 0 ) );
	memset( l.pBits, 0x5a, l.Pitch * 8 );
	OK( dst->UnlockRect( 0 ) );
	dst->Release();

	// A luminance source must replicate red into green and blue on a format conversion.
	OK( d.CreateOffscreenPlainSurface( 1, 1, D3DFMT_L8, D3DPOOL_DEFAULT, &s, nullptr ) );
	OK( s->LockRect( &l, nullptr, 0 ) );
	*(unsigned char *)l.pBits = 0x6a;
	OK( s->UnlockRect() );
	OK( d.StretchRect( s, nullptr, rt, nullptr, D3DTEXF_POINT ) );
	Pixel( rt, 2, 2, 0xff6a6a6a );
	s->Release();

	IDirect3DVolumeTexture9 *volume;
	OK( d.CreateVolumeTexture( 5, 3, 2, 1, 0, fmt, D3DPOOL_MANAGED, &volume, nullptr ) );
	D3DLOCKED_BOX box;
	OK( volume->LockBox( 0, &box, nullptr, 0 ) );
	CHECK( box.RowPitch == 20 && box.SlicePitch == 60 );
	*(DWORD *)( (char *)box.pBits + box.SlicePitch + box.RowPitch + 8 ) = 0x12345678;
	OK( volume->UnlockBox( 0 ) );
	D3DBOX region = {};
	region.Left = 2; region.Right = 3; region.Top = 1; region.Bottom = 2; region.Front = 1; region.Back = 2;
	OK( volume->LockBox( 0, &box, &region, D3DLOCK_READONLY ) );
	CHECK( *(DWORD *)box.pBits == 0x12345678 );
	OK( volume->UnlockBox( 0 ) );
	volume->Release();

	IDirect3DSurface9 *a, *b;
	OK( d.CreateDepthStencilSurface( 17, 13, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &a, nullptr ) );
	OK( d.CreateDepthStencilSurface( 17, 13, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &b, nullptr ) );
	OK( d.StretchRect( a, nullptr, b, nullptr, D3DTEXF_NONE ) );
	CHECK( d.StretchRect( a, &r, b, &r, D3DTEXF_NONE ) == D3DERR_INVALIDCALL );
	OK( d.BeginScene() );
	CHECK( d.StretchRect( a, nullptr, b, nullptr, D3DTEXF_NONE ) == D3DERR_INVALIDCALL );
	OK( d.EndScene() );
	a->Release();
	b->Release();
}

static void Matrices()
{
	ID3DXMatrixStack *stack;
	OK( D3DXCreateMatrixStack( 0, &stack ) );
	stack->Push();
	OK( stack->TranslateLocal( 4, 5, 6 ) );
	OK( stack->ScaleLocal( 2, 3, 4 ) );
	D3DXVECTOR3 x( 1, 0, 0 ), axis( 0, 0, 2 ), value;
	OK( stack->RotateAxisLocal( &axis, 1.57079633f ) );
	D3DXVec3TransformCoord( &value, &x, stack->GetTop() );
	CHECK( fabsf( value.x - 4 ) < .0001f && value.y == 8 && value.z == 6 );
	D3DXMATRIX inverse, p;
	float det = 0;
	CHECK( D3DXMatrixInverse( &inverse, &det, stack->GetTop() ) == &inverse );
	CHECK( fabsf( det - 24 ) < .0001f );
	stack->MultMatrix( &inverse );
	D3DXVec3TransformCoord( &value, &x, stack->GetTop() );
	CHECK( fabsf( value.x - 1 ) < .0001f && fabsf( value.y ) < .0001f && fabsf( value.z ) < .0001f );
	stack->Pop();
	CHECK( stack->GetTop()->m[3][0] == 0 );
	stack->Release();
	CHECK( D3DXMatrixPerspectiveRH( &p, 4, 2, 1, 10 ) == &p );
	value = D3DXVECTOR3( 2, 1, -1 );
	D3DXVec3TransformCoord( &value, &value, &p );
	CHECK( value.x == 1 && value.y == 1 && value.z == 0 );
	CHECK( D3DXMatrixOrthoOffCenterRH( &p, -3, 5, -1, 7, 1, 9 ) == &p );
	value = D3DXVECTOR3( -3, 7, -9 );
	D3DXVec3TransformCoord( &value, &value, &p );
	CHECK( value.x == -1 && value.y == 1 && value.z == 1 );
	CHECK( D3DXMatrixTranspose( &p, &p ) == &p );
	CHECK( p.m[0][3] == -.25f );
	D3DXMatrixTranslation( &p, 1, 2, 3 );
	D3DXMATRIX other = p;
	other.m[3][2] = 7;
	CHECK( other != p );
	D3DXPLANE plane = { 1, 2, 3, 4 };
	D3DXPlaneTransform( &plane, &plane, &p );
	CHECK( plane.a == 5 && plane.b == 10 && plane.c == 15 && plane.d == 4 );
}

static void Modes( IDirect3DDevice9 &d, D3DPRESENT_PARAMETERS pp )
{
	D3DGAMMARAMP ramp, actual;
	d.GetGammaRamp( 0, &ramp );
	CHECK( ramp.red[150] == 150 * 257 && ramp.blue[255] == 65535 );
	ramp.green[150] = 12345;
	d.SetGammaRamp( 0, D3DSGR_NO_CALIBRATION, &ramp );
	d.GetGammaRamp( 0, &actual );
	CHECK( !memcmp( &actual, &ramp, sizeof( ramp ) ) );
	pp.MultiSampleType = D3DMULTISAMPLE_4_SAMPLES;
	pp.BackBufferWidth = 23;
	pp.BackBufferHeight = 15;
	pp.Windowed = FALSE;
	OK( d.Reset( &pp ) );
	OK( d.Clear( 0, nullptr, 7, 0xff987654, 1, 0 ) );
	OK( d.Present( nullptr, nullptr, nullptr, nullptr ) );
	pp.MultiSampleType = D3DMULTISAMPLE_NONE;
	pp.Windowed = TRUE;
	pp.EnableAutoDepthStencil = FALSE;
	pp.AutoDepthStencilFormat = D3DFMT_UNKNOWN;
	OK( d.Reset( &pp ) );
	IDirect3DSurface9 *unbound;
	CHECK( d.GetDepthStencilSurface( &unbound ) == D3DERR_NOTFOUND && !unbound );
	CHECK( d.GetRenderTarget( 1, &unbound ) == D3DERR_NOTFOUND && !unbound );
	D3DVIEWPORT9 vp;
	OK( d.GetViewport( &vp ) );
	CHECK( vp.Width == 23 && vp.Height == 15 );
	CHECK( d.Clear( 0, nullptr, 7, 0, 1, 0 ) == D3DERR_INVALIDCALL );
	OK( d.Clear( 0, nullptr, 1, 0xff987654, 1, 0 ) );
	const RECT odd = { 1, 1, 22, 14 }, invalid = { 0, 0, 24, 15 };
	CHECK( d.Present( &invalid, nullptr, nullptr, nullptr ) == D3DERR_INVALIDCALL );
	OK( d.Present( &odd, nullptr, nullptr, nullptr ) );
	IDirect3DSurface9 *rt;
	OK( d.GetRenderTarget( 0, &rt ) );
	Pixel( rt, 22, 14, 0xff987654 );
	rt->Release();
}

// Small stock members, including the compiler comments covered by the bytecode hashes.
// The uncompressed and compressed VS combos have identical instructions, as do
// the regular and fast PS combos. The label chooses the values in the state buffer.
static const DWORD familyVS[] = {
	0xfffe0200, 0x0064fffe, 0x42415443, 0x0000001c, 0x0000015a, 0xfffe0200, 0x00000007, 0x0000001c,
	0x00000100, 0x00000153, 0x000000a8, 0x00300002, 0x00000002, 0x000000c0, 0x00000000, 0x000000d0,
	0x00340002, 0x00000002, 0x000000c0, 0x00000000, 0x000000e8, 0x00100002, 0x00000001, 0x000000f4,
	0x00000000, 0x00000104, 0x003a0002, 0x00000003, 0x0000010c, 0x00000000, 0x0000011c, 0x002f0002,
	0x00000001, 0x000000f4, 0x00000000, 0x0000012d, 0x00080002, 0x00000004, 0x00000138, 0x00000000,
	0x00000148, 0x000d0002, 0x00000001, 0x000000f4, 0x00000000, 0x73614263, 0x78655465, 0x65727574,
	0x6e617254, 0x726f6673, 0xabab006d, 0x00030001, 0x00040001, 0x00000002, 0x00000000, 0x74654463,
	0x546c6961, 0x75747865, 0x72546572, 0x66736e61, 0x006d726f, 0x676f4663, 0x61726150, 0xab00736d,
	0x00030001, 0x00040001, 0x00000001, 0x00000000, 0x646f4d63, 0xab006c65, 0x00030003, 0x00030004,
	0x00000035, 0x00000000, 0x646f4d63, 0x74616c75, 0x436e6f69, 0x726f6c6f, 0x69566300, 0x72507765,
	0xab006a6f, 0x00030003, 0x00040004, 0x00000001, 0x00000000, 0x65695663, 0x6f725077, 0x76005a6a,
	0x5f325f73, 0x694d0030, 0x736f7263, 0x2074666f, 0x20295228, 0x58443344, 0x68532039, 0x72656461,
	0x6d6f4320, 0x656c6970, 0x2e352072, 0x302e3430, 0x39332e30, 0xab003030, 0x0200001f, 0x80000000,
	0x900f0000, 0x0200001f, 0x80000005, 0x900f0001, 0x02000001, 0x80080000, 0xa0550000, 0x03000009,
	0x80010000, 0x90e40000, 0xa0e4003a, 0x03000009, 0x80020000, 0x90e40000, 0xa0e4003b, 0x03000009,
	0x80040000, 0x90e40000, 0xa0e4003c, 0x03000009, 0xc0010000, 0x80e40000, 0xa0e40008, 0x03000009,
	0xc0020000, 0x80e40000, 0xa0e40009, 0x03000009, 0xc0040000, 0x80e40000, 0xa0e4000a, 0x03000009,
	0xc0080000, 0x80e40000, 0xa0e4000b, 0x03000009, 0x80010002, 0x80e40000, 0xa0e4000d, 0x02000001,
	0xe0070007, 0x80e40000, 0x03000005, 0x80030001, 0x90550001, 0xa0e40031, 0x03000005, 0x80030000,
	0x90550001, 0xa0e40035, 0x04000004, 0xe0030000, 0x90000001, 0xa0e40030, 0x80e40001, 0x04000004,
	0xe0030003, 0x90000001, 0xa0e40034, 0x80e40000, 0x02000001, 0xe0030001, 0xa0000000, 0x02000001,
	0xe0030002, 0xa0000000, 0x02000001, 0xd00f0000, 0xa0e4002f, 0x04000004, 0x80080000, 0x81000002,
	0xa0ff0010, 0xa0000010, 0x02000001, 0xe0080007, 0x80000002, 0x0300000b, 0x80080000, 0x80ff0000,
	0xa0aa0010, 0x02000001, 0xd00f0001, 0x80ff0000, 0x02000001, 0xc00f0001, 0x80ff0000, 0x0000ffff,
};
static const DWORD familyPS[] = {
	0xffff0201, 0x0059fffe, 0x42415443, 0x0000001c, 0x00000135, 0xffff0201, 0x00000006, 0x0000001c,
	0x00000100, 0x0000012e, 0x00000094, 0x00000003, 0x00020001, 0x000000a8, 0x00000000, 0x000000b8,
	0x00010003, 0x00060001, 0x000000c8, 0x00000000, 0x000000d8, 0x001e0002, 0x007a0001, 0x000000e4,
	0x00000000, 0x000000f4, 0x000b0002, 0x002e0001, 0x000000e4, 0x00000000, 0x00000100, 0x001d0002,
	0x00760001, 0x000000e4, 0x00000000, 0x00000111, 0x000c0002, 0x00320001, 0x000000e4, 0x00000000,
	0x65736142, 0x74786554, 0x53657275, 0x6c706d61, 0xab007265, 0x000c0004, 0x00010001, 0x00000001,
	0x00000000, 0x6867694c, 0x70616d74, 0x706d6153, 0x0072656c, 0x000c0004, 0x00010001, 0x00000001,
	0x00000000, 0x67694c63, 0x63537468, 0x00656c61, 0x00030001, 0x00040001, 0x00000001, 0x00000000,
	0x6f465f67, 0x72615067, 0x00736d61, 0x694c5f67, 0x7261656e, 0x43676f46, 0x726f6c6f, 0x545f6700,
	0x56746e69, 0x65756c61, 0x646e4173, 0x6867694c, 0x70616d74, 0x6c616353, 0x73700065, 0x625f325f,
	0x63694d00, 0x6f736f72, 0x28207466, 0x48202952, 0x204c534c, 0x64616853, 0x43207265, 0x69706d6f,
	0x2072656c, 0x312e3031, 0xababab00, 0x0200001f, 0x80000000, 0xb0030000, 0x0200001f, 0x80000000,
	0xb0030002, 0x0200001f, 0x80000000, 0xb00f0004, 0x0200001f, 0x80000000, 0x900f0000, 0x0200001f,
	0x90000000, 0xa00f0800, 0x0200001f, 0x90000000, 0xa00f0801, 0x03000042, 0x800f0000, 0xb0e40002,
	0xa0e40801, 0x03000042, 0x800f0001, 0xb0e40000, 0xa0e40800, 0x04000004, 0x80080000, 0xb0ff0004,
	0xa0ff000b, 0xa100000b, 0x0300000a, 0x80180002, 0x80ff0000, 0xa0aa000b, 0x03000005, 0x80080000,
	0x80ff0002, 0x80ff0002, 0x03000005, 0x80070000, 0x80e40000, 0xa0e4000c, 0x03000005, 0x80070001,
	0x80e40001, 0x90e40000, 0x03000005, 0x80070000, 0x80e40000, 0x80e40001, 0x03000005, 0x80070001,
	0x80e40000, 0xa000001e, 0x02000001, 0x80010002, 0xa000001e, 0x04000004, 0x80070000, 0x80e40000,
	0x81000002, 0xa0e4001d, 0x04000004, 0x80070000, 0x80ff0000, 0x80e40000, 0x80e40001, 0x03000005,
	0x80010001, 0x90ff0000, 0xa0ff000c, 0x03000005, 0x80080000, 0x80000001, 0x80ff0001, 0x02000001,
	0x800f0800, 0x80e40000, 0x0000ffff,
};

static void Families( IDirect3DDevice9 &d, IDirect3DSurface9 *rt, IDirect3DVertexShader9 *vs, IDirect3DPixelShader9 *ps )
{
	const char *vname = "unlitgeneric_vs20", *pname = "lightmappedgeneric_ps20b";
	char v0[] = "vs-file unlitgeneric_vs20 vs-index 0 vs-combo 0";
	char v1[] = "vs-file unlitgeneric_vs20 vs-index 0 vs-combo 1";
	char p0[] = "ps-file lightmappedgeneric_ps20b ps-index 0 ps-combo 0";
	char p2[] = "ps-file lightmappedgeneric_ps20b ps-index 0 ps-combo 2";
	const uint32 centroid = 12;
	IDirect3DVertexShader9 *a, *b;
	IDirect3DPixelShader9 *x, *y, *replacement;
	OK( d.CreateVertexShader( familyVS, &a, vname, v0 ) );
	OK( d.CreateVertexShader( familyVS, &b, vname, v1 ) );
	OK( d.CreatePixelShader( familyPS, &x, pname, p0, &centroid ) );
	OK( d.CreatePixelShader( familyPS, &y, pname, p2 ) );
	CHECK( a->m_family.member && b->m_family.member && a->m_shader == b->m_shader );
	CHECK( a->m_family.consts[0][0] == 0 && b->m_family.consts[0][0] == 1 );
	CHECK( x->m_family.member && y->m_family.member && x->m_shader == y->m_shader );
	CHECK( x->m_family.consts[0][1] == 0 && y->m_family.consts[0][1] == 1 );
	CHECK( x->m_family.samplerMask == 3 && x->m_family.highWater == 31 && x->m_family.colorOutputs == 1 );
	CHECK( a->m_family.highWater == 61 );
	CHECK( x->m_shader->m_centroidMask == centroid );
	MtlFamilyValues f = y->m_family;
	f.intMask |= 1u << 6;
	f.ints[6] = 4;
	MtlPSState block = {};
	MtlFamilyFillState( f, block.pb, block.pi, block.fc );
	CHECK( block.fc[0][1] == 1 && block.pi[6][0] == 4 && block.pi[6][2] == 1 );
	for ( int i = 0; i < 16; ++i )
		CHECK( block.pb[i] == ( ( f.bools >> i ) & 1 ) );
	OK( d.CreatePixelShader( colorPS, &replacement, pname, p0, &centroid ) );
	CHECK( !replacement->m_family.member && replacement->m_shader != x->m_shader );
	replacement->Release();

	MtlSnapshotState pass;
	d.WarmProgramPair( a, ps, pass );
	d.WarmProgramPair( vs, x, pass );
	d.WarmProgramPair( a, x, pass );
	d.WaitPipelinesAhead( "families" );
	CMtlDevice *dev = d.Mtl();
	CHECK( !dev->m_aheadFailed );
	// The other startup programs can still be compiling in parallel with
	// this pair. Check them all before taking the draw-time counters.
	for ( CMtlShader *sh : dev->m_families )
	{
		CHECK( sh );
		for ( int i = 0; i < 10000 && sh->m_xlatState.load() != kMtlXlatDone; ++i )
			usleep( 100 );
		CHECK( sh->m_xlatState.load() == kMtlXlatDone && sh->m_compileGroup );
		CHECK( dispatch_group_wait( sh->m_compileGroup, dispatch_time( DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC ) ) == 0 && sh->m_library );
	}
	const uint builds = dev->m_statPlayBuilds.load(), compiled = dev->m_shadersCompiled.load();
	const uint later = dev->m_laterBuilt;
	const float identity[4][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 } };
	OK( d.SetVertexShaderConstantF( 0, identity[1], 1 ) );
	OK( d.SetVertexShaderConstantF( 8, identity[0], 4 ) );
	OK( d.SetVertexShaderConstantF( 58, identity[0], 3 ) );
	const float fog[] = { -1, 0, 1, 0 };
	OK( d.SetPixelShaderConstantF( 11, fog, 1 ) );
	OK( d.SetPixelShaderConstantF( 29, identity[1], 1 ) );
	auto draw = [&]( IDirect3DVertexShader9 *v, IDirect3DPixelShader9 *p, DWORD expected )
	{
		OK( d.SetVertexShader( v ) );
		OK( d.SetPixelShader( p ) );
		// x and y share a program. Switching handles must invalidate all samplers
		// before feedback and depth checks inspect the new member.
		if ( p == y )
		{
			CHECK( d.m_nDirtyTextures == ~0u && d.m_nDirtySamplers == ~0u );
			CHECK( MtlDrawSamplerMask( &d ) == y->m_family.samplerMask );
		}
		OK( d.Clear( 0, nullptr, 7, 0xff0000ff, 1, 0 ) );
		OK( d.DrawPrimitiveUP( D3DPT_TRIANGLELIST, 1, tri, sizeof( tri[0] ) ) );
		Pixel( rt, 4, 4, expected );
	};
	// First use runs the general pipelines. Once the jobs finish the very
	// same draws select specialised functions. The dummy samplers read zero.
	for ( int i = 0; i < 2; ++i )
	{
		draw( a, ps, 0xffff0000 );
		draw( vs, x, 0x0000ff00 );
		draw( b, y, 0x0000ff00 );
		CHECK( dispatch_group_wait( dev->m_aheadGroup, dispatch_time( DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC ) ) == 0 );
		CHECK( dev->m_laterBuilt == later + 3 && !dev->m_aheadFailed );
	}
	CHECK( dev->m_statPlayBuilds == builds && dev->m_shadersCompiled == compiled && dev->m_statDrawCompiles == 0 );
	OK( d.SetVertexShader( vs ) );
	OK( d.SetPixelShader( ps ) );
	a->Release();
	b->Release();
	x->Release();
	y->Release();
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
	Families( d, rt, vs, ps );
	// Separate full clears must preserve each other's attachments. Use the
	// linear view for the colour clear even if sRGB writes are enabled later.
	OK( d.Clear( 0, nullptr, D3DCLEAR_TARGET, 0xff808080, 1, 0 ) );
	OK( d.Clear( 0, nullptr, D3DCLEAR_ZBUFFER, 0, .25f, 0 ) );
	state( D3DRS_SRGBWRITEENABLE, TRUE );
	state( D3DRS_ZFUNC, D3DCMP_LESS );
	draw();
	Pixel( rt, 4, 4, 0xff808080 );
	state( D3DRS_SRGBWRITEENABLE, FALSE );
	state( D3DRS_ZFUNC, D3DCMP_LESSEQUAL );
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
	// A texture view spans every cube face and mip. Drawing to different
	// subresources must switch attachments even when the Metal view is unchanged.
	IDirect3DCubeTexture9 *cube;
	OK( d.CreateCubeTexture( 8, 2, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &cube, nullptr ) );
	IDirect3DSurface9 *faces[3];
	for ( int i = 0; i < 3; ++i )
	{
		OK( cube->GetCubeMapSurface( (D3DCUBEMAP_FACES)( i != 0 ), i == 2, &faces[i] ) );
		OK( d.SetRenderTarget( 0, faces[i] ) );
		float color[4] = { 0, 0, 0, 1 };
		color[i] = 1;
		OK( d.SetPixelShaderConstantF( 0, color, 1 ) );
		draw();
	}
	OK( d.SetRenderTarget( 0, rt ) );
	for ( int i = 0; i < 3; ++i )
	{
		OK( d.StretchRect( faces[i], nullptr, rt, nullptr, D3DTEXF_POINT ) );
		Pixel( rt, 6, 6, 0xff000000 | ( 0xff0000 >> ( 8 * i ) ) );
		faces[i]->Release();
	}
	cube->Release();
	OK( d.SetPixelShaderConstantF( 0, red, 1 ) );
	// Half-pixel convention. This edge maps to D3D x=4.25, so x=4 is outside.
	const float edge = 2.0f * 4.25f / 17.0f - 1;
	const float clipped[][4] = { { edge, -1, .5f, 1 }, { edge, 3, .5f, 1 }, { 4, -1, .5f, 1 } };
	OK( d.Clear( 0, nullptr, 1, 0, 1, 0 ) );
	OK( d.DrawPrimitiveUP( D3DPT_TRIANGLELIST, 1, clipped, 16 ) );
	Pixel( rt, 4, 5, 0 );
	Pixel( rt, 5, 5, 0xffff0000 );

	for ( int plane = 0; plane < 6; ++plane )
	{
		const float clip[] = { 1, 0, 0, 0 };
		OK( d.SetClipPlane( plane, clip ) );
		state( D3DRS_CLIPPLANEENABLE, 1 << plane );
		OK( d.Clear( 0, nullptr, 1, 0, 1, 0 ) );
		draw();
		Pixel( rt, 3, 4, 0 );
		Pixel( rt, 12, 4, 0xffff0000 );
	}
	state( D3DRS_CLIPPLANEENABLE, 0 );
	CHECK( d.SetClipPlane( 6, red ) == D3DERR_INVALIDCALL );

	// Intersect the viewport, scissor and every explicit clear rectangle. Ordinary
	// clears ignore channel masks, alpha test and depth/stencil write enables.
	OK( d.Clear( 0, nullptr, 7, 0, 1, 0 ) );
	const D3DVIEWPORT9 inner = { 2, 2, 11, 8, .25f, .5f };
	const RECT box = { 0, 3, 8, 12 };
	OK( d.SetViewport( &inner ) );
	OK( d.SetScissorRect( &box ) );
	state( D3DRS_SCISSORTESTENABLE, TRUE );
	state( D3DRS_COLORWRITEENABLE, 0 );
	state( D3DRS_STENCILWRITEMASK, 0 );
	state( D3DRS_ZWRITEENABLE, FALSE );
	D3DRECT rects[20] = {};
	rects[19] = { 0, 0, 16, 12 };
	OK( d.Clear( 20, rects, 7, 0xffabcdef, .375f, 9 ) );
	Pixel( rt, 2, 3, 0xffabcdef );
	Pixel( rt, 1, 3, 0 );
	Pixel( rt, 3, 2, 0 );
	Pixel( rt, 7, 9, 0xffabcdef );
	Pixel( rt, 8, 9, 0 );
	Pixel( rt, 7, 10, 0 );
	state( D3DRS_COLORWRITEENABLE, 15 );
	state( D3DRS_ZENABLE, TRUE );
	state( D3DRS_STENCILENABLE, TRUE );
	state( D3DRS_STENCILREF, 9 );
	state( D3DRS_ZFUNC, D3DCMP_LESSEQUAL );
	draw();
	Pixel( rt, 4, 4, 0xffff0000 );
	OK( d.SetRenderTarget( 0, rt ) );
	D3DVIEWPORT9 vp;
	RECT full;
	OK( d.GetViewport( &vp ) );
	OK( d.GetScissorRect( &full ) );
	CHECK( !vp.X && !vp.Y && vp.Width == 17 && vp.Height == 13 && vp.MinZ == 0 && vp.MaxZ == 1 );
	CHECK( !full.left && !full.top && full.right == 17 && full.bottom == 13 );
	state( D3DRS_STENCILENABLE, FALSE );
	state( D3DRS_STENCILWRITEMASK, 255 );
	state( D3DRS_SCISSORTESTENABLE, FALSE );

	// A slope of 1/34 in window Z increases the test depth by 1/34 with slope scale 1.
	auto bits = []( float f ) { DWORD word; memcpy( &word, &f, 4 ); return word; };
	const float slope[][4] = { { -1, -1, 0, 1 }, { -1, 3, 0, 1 }, { 3, -1, 1, 1 } };
	state( D3DRS_SLOPESCALEDEPTHBIAS, bits( 1 ) );
	OK( d.Clear( 0, nullptr, 3, 0, 4.5f / 34, 0 ) );
	OK( d.DrawPrimitiveUP( D3DPT_TRIANGLELIST, 1, slope, 16 ) );
	Pixel( rt, 3, 4, 0xffff0000 );
	Pixel( rt, 4, 4, 0 );
	state( D3DRS_SLOPESCALEDEPTHBIAS, 0 );
	IDirect3DSurface9 *originalZ;
	OK( d.GetDepthStencilSurface( &originalZ ) );
	const D3DFORMAT formats[] = { D3DFMT_D16, D3DFMT_D24X8, D3DFMT_D24S8, D3DFMT_D32 };
	for ( D3DFORMAT fmt : formats )
	{
		IDirect3DSurface9 *z;
		OK( d.CreateDepthStencilSurface( 17, 13, fmt, D3DMULTISAMPLE_NONE, 0, FALSE, &z, nullptr ) );
		OK( d.SetDepthStencilSurface( z ) );
		for ( int sign = -1; sign <= 1; sign += 2 )
		{
			state( D3DRS_DEPTHBIAS, bits( sign * .125f ) );
			OK( d.Clear( 0, nullptr, 3, 0, .5f + sign * .125f - .001f, 0 ) );
			draw();
			Pixel( rt, 4, 4, 0 );
			OK( d.Clear( 0, nullptr, 3, 0, .5f + sign * .125f + .001f, 0 ) );
			draw();
			Pixel( rt, 4, 4, 0xffff0000 );
		}
		// A vertex on a clip boundary remains visible when bias pulls it inward.
		for ( int end = 0; end <= 1; ++end )
		{
			float boundary[3][4];
			memcpy( boundary, tri, sizeof( tri ) );
			for ( auto &v : boundary )
				v[2] = end;
			state( D3DRS_DEPTHBIAS, bits( end ? -.125f : .125f ) );
			OK( d.Clear( 0, nullptr, 3, 0, end ? .876f : .126f, 0 ) );
			OK( d.DrawPrimitiveUP( D3DPT_TRIANGLELIST, 1, boundary, 16 ) );
			Pixel( rt, 4, 4, 0xffff0000 );
			OK( d.Clear( 0, nullptr, 3, 0, end ? .874f : .124f, 0 ) );
			OK( d.DrawPrimitiveUP( D3DPT_TRIANGLELIST, 1, boundary, 16 ) );
			Pixel( rt, 4, 4, 0 );
		}
		z->Release();
	}
	state( D3DRS_DEPTHBIAS, 0 );
	state( D3DRS_ZENABLE, FALSE );
	state( D3DRS_ZWRITEENABLE, TRUE );
	OK( d.SetDepthStencilSurface( originalZ ) );
	originalZ->Release();

	// Independent equations, dynamic blend constant, and masked channels.
	state( D3DRS_ALPHABLENDENABLE, TRUE );
	state( D3DRS_SEPARATEALPHABLENDENABLE, TRUE );
	state( D3DRS_SRCBLEND, D3DBLEND_BLENDFACTOR );
	state( D3DRS_DESTBLEND, D3DBLEND_INVBLENDFACTOR );
	state( D3DRS_SRCBLENDALPHA, D3DBLEND_ONE );
	state( D3DRS_DESTBLENDALPHA, D3DBLEND_ONE );
	state( D3DRS_BLENDOPALPHA, D3DBLENDOP_SUBTRACT );
	for ( int r = 16; r < 250; r += 80 )
	{
		state( D3DRS_BLENDFACTOR, ( r << 16 ) | 64 );
		OK( d.Clear( 0, nullptr, 1, 0x400000ff, 1, 0 ) );
		draw();
		Pixel( rt, 4, 4, 0xbf0000bf | ( r << 16 ), 1 );
	}
	state( D3DRS_ALPHABLENDENABLE, FALSE );
	state( D3DRS_SEPARATEALPHABLENDENABLE, FALSE );
	state( D3DRS_ALPHATESTENABLE, TRUE );
	state( D3DRS_ALPHAREF, 255 );
	for ( int f = 1; f <= 8; ++f )
	{
		state( D3DRS_ALPHAFUNC, f );
		OK( d.Clear( 0, nullptr, 1, 0, 1, 0 ) );
		draw();
		const bool passes = f == D3DCMP_EQUAL || f == D3DCMP_LESSEQUAL || f == D3DCMP_GREATEREQUAL || f == D3DCMP_ALWAYS;
		Pixel( rt, 4, 4, passes ? 0xffff0000 : 0 );
	}
	state( D3DRS_ALPHATESTENABLE, FALSE );

	Draws( d, rt );
	Stencil( d, rt, ps );
	Blend( d, rt, ps );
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
	D3DLOCKED_RECT crop;
	CHECK( !ms->ReadColorRect( 16, 0, 2, 1, &crop ) );
	CHECK( ms->ReadColorRect( 2, 2, 3, 2, &crop ) );
	CHECK( crop.Pitch == 12 );
	CHECK( ((DWORD *)crop.pBits)[0] == 0xff0000ff );
	CHECK( ((DWORD *)crop.pBits)[1] == 0xff00ff00 );
	CHECK( ((DWORD *)crop.pBits)[3] == 0xff00ff00 );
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
	// A full MSAA copy must leave independent surfaces. Changing the
	// destination cannot change a second read of the original samples.
	IDirect3DTexture9 *copyTexture;
	IDirect3DSurface9 *copy;
	OK( d.CreateTexture( 17, 13, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &copyTexture, nullptr ) );
	OK( copyTexture->GetSurfaceLevel( 0, &copy ) );
	OK( d.StretchRect( ms, nullptr, copy, nullptr, D3DTEXF_NONE ) );
	OK( d.StretchRect( copy, nullptr, rt, nullptr, D3DTEXF_NONE ) );
	Pixel( rt, 1, 1, 0xffbcbcbc, 1 );
	OK( d.SetRenderTarget( 0, copy ) );
	OK( d.Clear( 0, nullptr, 1, 0xff00ff00, 1, 0 ) );
	OK( d.StretchRect( ms, nullptr, rt, nullptr, D3DTEXF_NONE ) );
	Pixel( rt, 1, 1, 0xffbcbcbc, 1 );
	Pixel( rt, 4, 4, 0xff808080, 1 );
	OK( d.StretchRect( copy, nullptr, rt, nullptr, D3DTEXF_NONE ) );
	Pixel( rt, 4, 4, 0xff00ff00 );
	OK( d.SetRenderTarget( 0, ms ) );
	copy->Release();
	copyTexture->Release();
	state( D3DRS_SRGBWRITEENABLE, FALSE );
	state( D3DRS_SCISSORTESTENABLE, FALSE );
	state( D3DRS_ADAPTIVETESS_Y, TRUE );
	state( D3DRS_ALPHATESTENABLE, TRUE );
	state( D3DRS_ALPHAFUNC, D3DCMP_GREATER );
	state( D3DRS_ALPHAREF, 64 );
	const float coverage[] = { 1, 0, 0, .5f };
	OK( d.SetPixelShaderConstantF( 0, coverage, 1 ) );
	OK( d.Clear( 0, nullptr, 1, 0, 1, 0 ) );
	draw();
	OK( d.StretchRect( ms, nullptr, rt, nullptr, D3DTEXF_NONE ) );
	Pixel( rt, 4, 4, 0x40800000, 1 );
	// A vertex-only draw leaves the samples intact. Its sRGB write state
	// still selects the view used for the following resolve. Repeat after
	// the pass has learned to resolve through its original linear view.
	for ( int i = 0; i < 2; ++i )
	{
		OK( d.Clear( 0, nullptr, 1, 0, 1, 0 ) );
		draw();
		OK( d.SetPixelShader( nullptr ) );
		state( D3DRS_SRGBWRITEENABLE, TRUE );
		draw();
		OK( d.StretchRect( ms, nullptr, rt, nullptr, D3DTEXF_NONE ) );
		Pixel( rt, 4, 4, 0x40bc0000, 1 );
		state( D3DRS_SRGBWRITEENABLE, FALSE );
		OK( d.SetPixelShader( ps ) );
	}
	state( D3DRS_ALPHAREF, 192 );
	OK( d.Clear( 0, nullptr, 1, 0, 1, 0 ) );
	draw();
	OK( d.StretchRect( ms, nullptr, rt, nullptr, D3DTEXF_NONE ) );
	Pixel( rt, 4, 4, 0 );
	state( D3DRS_ADAPTIVETESS_Y, FALSE );
	state( D3DRS_ALPHATESTENABLE, FALSE );
	OK( d.SetRenderTarget( 0, rt ) );
	OK( d.SetDepthStencilSurface( ds ) );
	ds->Release();
	ms->Release();
	Sampling( d, rt );
	Registers( d, rt );
	Streams( d, rt );
	Resources( d, rt );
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
		Matrices();
		Test( d );
		Modes( d, pp );
	}
	if ( failures )
		return 1;
	printf( "%s: %d checks passed\n", CommandLine()->FindParm( "-mtl_emulate_nonapple" ) ? "Mac2" : "native", checks );
}
