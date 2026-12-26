// Floating-point draws through the same translator and specialization as the corpus.
#include <cmath>
#include <array>

static bool CompileTest( id<MTLDevice> device, MTLCompileOptions *opts, Shader &s )
{
	std::string msl, error;
	if ( !Translate( s, &msl, &error ) )
	{
		fprintf( stderr, "%s: %s\n", s.label.c_str(), error.c_str() );
		return false;
	}
	NSError *err = nil;
	s.library = [device newLibraryWithSource:[NSString stringWithUTF8String:msl.c_str()] options:opts error:&err];
	if ( !s.library )
		fprintf( stderr, "%s: %s\n", s.label.c_str(), err.localizedDescription.UTF8String );
	return s.library != nil;
}

static int Numeric( id<MTLDevice> device, MTLCompileOptions *opts )
{
	using Pixel = std::array<float, 4>;
	// Pass v0 through as position and c0 as COLOR0. SM3 deliberately declares position on o2.
	Shader vs[5];
	vs[0].tokens = { 0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
		0x02000001, 0xc00f0000, 0x90e40000, 0x02000001, 0xd00f0000, 0xa0e40000, 0xffff };
	vs[1].tokens = { 0xfffe0300, 0x0200001f, 0x80000000, 0x900f0000,
		0x0200001f, 0x80000000, 0xe00f0002, 0x0200001f, 0x8000000a, 0xe00f0000,
		0x02000001, 0xe00f0002, 0x90e40000, 0x02000001, 0xe00f0000, 0xa0e40000, 0xffff };
	vs[2].tokens = vs[1].tokens;
	vs[2].tokens.insert( vs[2].tokens.begin() + 4, { 0x0200001f, 0x8000000a, 0x900f0001 } );
	vs[2].tokens[vs[2].tokens.size() - 2] = 0x90e40001;
	// mov oPts, c0.w and its vs_3_0 equivalent with dcl_psize o4.
	vs[3].tokens = vs[0].tokens;
	vs[3].tokens.insert( vs[3].tokens.end() - 1, { 0x02000001, 0xc00f0002, 0xa0ff0000 } );
	vs[4].tokens = vs[1].tokens;
	vs[4].tokens.insert( vs[4].tokens.begin() + 10, { 0x0200001f, 0x80000004, 0xe00f0004 } );
	vs[4].tokens.insert( vs[4].tokens.end() - 1, { 0x02000001, 0xe00f0004, 0xa0ff0000 } );
	for ( auto &s : vs )
		if ( !CompileTest( device, opts, s ) )
			return 1;
	id<MTLCommandQueue> queue = [device newCommandQueue];
	MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:1 height:1 mipmapped:NO];
	desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	desc.storageMode = MTLStorageModePrivate;
	id<MTLTexture> target = [device newTextureWithDescriptor:desc];
	id<MTLTexture> color = [device newTextureWithDescriptor:desc];
	desc.width = desc.height = 5;
	id<MTLTexture> pointTarget = [device newTextureWithDescriptor:desc];
	// Mac2 GPUs can share a readback buffer with the CPU even when textures must be private.
	id<MTLBuffer> readback = [device newBufferWithLength:25 * sizeof( Pixel ) options:MTLResourceStorageModeShared];
	desc.width = desc.height = 1;
	desc.pixelFormat = MTLPixelFormatDepth32Float;
	id<MTLTexture> depth = [device newTextureWithDescriptor:desc];
	MTLRenderPassDescriptor *clear = [MTLRenderPassDescriptor renderPassDescriptor];
	clear.depthAttachment.texture = depth;
	clear.depthAttachment.loadAction = MTLLoadActionClear;
	clear.depthAttachment.storeAction = MTLStoreActionStore;
	clear.depthAttachment.clearDepth = 0.5;
	clear.colorAttachments[0].texture = color;
	clear.colorAttachments[0].loadAction = MTLLoadActionClear;
	clear.colorAttachments[0].storeAction = MTLStoreActionStore;
	clear.colorAttachments[0].clearColor = MTLClearColorMake( 0.25, 0.5, 0.75, 1 );
	id<MTLCommandBuffer> init = [queue commandBuffer];
	[[init renderCommandEncoderWithDescriptor:clear] endEncoding];
	[init commit];

	int tests = 0, failed = 0;
	int pointWidth = 0;
	uint32 type = 0, clip = 0;
	bool blend = false;
	auto draw = [&]( const char *name, int vertex, std::vector<uint32> code, Pixel input, Pixel expected, int sampler )
	{
		tests++;
		Shader ps;
		ps.label = name;
		ps.tokens = std::move( code );
		if ( !CompileTest( device, opts, ps ) )
		{
			failed++;
			return;
		}
		NSError *err = nil;
		const auto topology = pointWidth ? MTLPrimitiveTopologyClassPoint : MTLPrimitiveTopologyClassTriangle;
		id<MTLRenderPipelineState> pipeline = Pipeline( device, vs[vertex], ps, &err, sampler == 2 ? 1 : 0, blend, topology );
		if ( !pipeline )
		{
			fprintf( stderr, "%s: %s\n", name, err.localizedDescription.UTF8String );
			failed++;
			return;
		}

		MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
		pass.colorAttachments[0].texture = pointWidth ? pointTarget : target;
		pass.colorAttachments[0].loadAction = MTLLoadActionClear;
		pass.colorAttachments[0].storeAction = MTLStoreActionStore;
		pass.colorAttachments[0].clearColor = MTLClearColorMake( 0, 0, 0, 0 );
		id<MTLCommandBuffer> cmd = [queue commandBuffer];
		id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
		[enc setRenderPipelineState:pipeline];
		float vertices[] = { -1,-1,0,1, 3,-1,0,1, -1,3,0,1 };
		if ( pointWidth )
			vertices[0] = vertices[1] = 0;
		uint32 state[144] = {};
		state[92] = clip;
		state[143] = 0xbf800000; // plane 5, -w
		state[97] = ( type << 3 ) | 1; // attr[1], stream 1
		state[121] = sizeof( input );
		state[96] = 4 << 3; // attr[0], FLOAT4 on stream 0
		state[112] = 16; // stride[0]
		state[120] = sizeof( vertices ); // length[0]
		[enc setVertexBytes:input.data() length:sizeof( input ) atIndex:0];
		[enc setVertexBytes:state length:sizeof( state ) atIndex:1];
		for ( int i = 2; i <= 6; i++ )
			[enc setVertexBytes:vertices length:sizeof( vertices ) atIndex:i];
		[enc setFragmentBytes:input.data() length:sizeof( input ) atIndex:0];
		[enc setVertexBytes:input.data() length:sizeof( input ) atIndex:3];
		uint32 psState[96] = {};
		if ( blend )
		{
			psState[83] = 14; // BLENDFACTOR
			psState[84] = 1; // ZERO
			psState[85] = 1; // ADD
			psState[86] = 15;
			psState[88] = 15; // INVBLENDFACTOR
			psState[89] = 1;
			psState[90] = 1;
			psState[91] = 0x80402010;
		}
		[enc setFragmentBytes:psState length:sizeof( psState ) atIndex:1];
		if ( sampler )
		{
			MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
			if ( sampler == 2 )
				sd.compareFunction = MTLCompareFunctionLessEqual;
			[enc setFragmentSamplerState:[device newSamplerStateWithDescriptor:sd] atIndex:0];
			[enc setFragmentTexture:( sampler == 2 ? depth : color ) atIndex:0];
		}
		if ( pointWidth )
			[enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:1];
		else
			[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
		[enc endEncoding];
		const NSUInteger side = pointWidth ? 5 : 1;
		id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
		[blit copyFromTexture:pointWidth ? pointTarget : target sourceSlice:0 sourceLevel:0
			sourceOrigin:MTLOriginMake( 0, 0, 0 ) sourceSize:MTLSizeMake( side, side, 1 )
			toBuffer:readback destinationOffset:0 destinationBytesPerRow:side * sizeof( Pixel ) destinationBytesPerImage:0];
		[blit endEncoding];
		[cmd commit];
		[cmd waitUntilCompleted];
		if ( pointWidth )
		{
			Pixel pixels[5][5];
			memcpy( pixels, readback.contents, sizeof( pixels ) );
			for ( int y = 0; y < 5; y++ )
				for ( int x = 0; x < 5; x++ )
				{
					const bool covered = abs( x - 2 ) <= pointWidth / 2 && abs( y - 2 ) <= pointWidth / 2;
					if ( cmd.error || pixels[y][x] != ( covered ? expected : Pixel{} ) )
					{
						fprintf( stderr, "%s: wrong coverage at (%d, %d)\n", name, x, y );
						failed++;
						return;
					}
				}
			return;
		}
		Pixel result;
		memcpy( result.data(), readback.contents, sizeof( result ) );
		for ( int i = 0; i < 4; i++ )
		{
			if ( cmd.error || !( result[i] == expected[i] || fabsf( result[i] - expected[i] ) < 1e-5f ) )
			{
				fprintf( stderr, "%s channel %d expected %g, got %g (%s)\n", name, i, expected[i], result[i], cmd.error.localizedDescription.UTF8String );
				failed++;
				break;
			}
		}
	};
	const Pixel raw = { -2, 0.25, 3, 1 }, clamped = { 0, 0.25, 1, 1 }, zero = {}, one = { 1, 1, 1, 1 };
	Shader solid;
	solid.tokens = { 0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff };
	if ( !CompileTest( device, opts, solid ) )
		return 1;
	for ( auto topology : { MTLPrimitiveTopologyClassLine, MTLPrimitiveTopologyClassTriangle } )
	{
		tests++;
		NSError *err = nil;
		if ( !Pipeline( device, vs[4], solid, &err, 0, false, topology ) )
		{
			fprintf( stderr, "non-point pipeline: %s\n", err.localizedDescription.UTF8String );
			failed++;
		}
	}
	const Pixel weights = { 0.25, 0.5, 1, 3 };
	pointWidth = 1;
	draw( "default point", 1, solid.tokens, weights, weights, 0 );
	pointWidth = 3;
	draw( "oPts", 3, solid.tokens, weights, weights, 0 );
	draw( "PSIZE", 4, solid.tokens, weights, weights, 0 );
	pointWidth = 0;
	for ( int v = 0; v < 2; v++ )
		for ( int p = 0; p < 2; p++ )
			draw( "COLOR0", v, { p ? 0xffff0300u : 0xffff0200u, 0x0200001f, 0x8000000a, 0x900f0000,
				0x02000001, 0x800f0800, 0x90e40000, 0xffff }, raw, v && p ? raw : clamped, 0 );
	draw( "missing TEXCOORD", 1, { 0xffff0300, 0x0200001f, 0x80030005, 0x900f0000,
		0x02000001, 0x800f0800, 0x90e40000, 0xffff }, raw, zero, 0 );
	draw( "rsq/log/pow", 0, { 0xffff0200, 0x02000007, 0x80010000, 0xa0550000, 0x0200000f, 0x80020000, 0xa0550000,
		0x03000020, 0x800c0000, 0xa0000000, 0xa0aa0000, 0x02000001, 0x800f0800, 0x80e40000, 0xffff },
		{ -2, 0, 3, 1 }, { INFINITY, -FLT_MAX, 8, 8 }, 0 );
	draw( "nrm", 0, { 0xffff0300, 0x02000024, 0x800f0000, 0xa0e40000, 0x02000001, 0x800f0800, 0x80e40000, 0xffff }, zero, zero, 0 );
	const std::vector<uint32> kill = { 0xffff0200, 0x02000001, 0x800f0000, 0xa0e40000, 0x01000041, 0x800f0000,
		0x02000001, 0x800f0800, 0x80e40000, 0xffff };
	draw( "texkill z", 0, kill, { 1, 1, -1, 1 }, zero, 0 );
	draw( "texkill w", 0, kill, { 1, 1, 0, -1 }, { 1, 1, 0, -1 }, 0 );
	const std::vector<uint32> proj = { 0xffff0201, 0x0200001f, 0x90000000, 0xa00f0800, 0x03010042, 0x800f0000,
		0xa0e40000, 0xa0e40800, 0x02000001, 0x800f0800, 0x80e40000, 0xffff };
	draw( "projected color", 0, proj, { 1, 1, 0.8, 2 }, { 0.25, 0.5, 0.75, 1 }, 1 );
	draw( "projected depth pass", 0, proj, { 1, 1, 0.8, 2 }, one, 2 );
	draw( "projected depth fail", 0, proj, { 1, 1, 1.2, 2 }, zero, 2 );
	// The same 2D slot must support ordinary, biased, explicit LOD and gradient samples.
	for ( uint32 version : { 0xffff0200u, 0xffff0201u, 0xffff0300u } )
	{
		auto code = proj;
		code[0] = version;
		draw( "texldp", 0, code, { 1, 1, 0.8, 2 }, one, 2 );
		code[4] = 0x03020042;
		draw( "texldb", 0, code, { 0.5, 0.5, 0.4, 0 }, one, 2 );
	}
	auto lod = proj;
	lod[0] = 0xffff0300;
	lod[4] = 0x0300005f;
	draw( "texldl", 0, lod, { 0.5, 0.5, 0.4, 0 }, one, 2 );
	lod[4] = 0x0500005d;
	lod.insert( lod.begin() + 8, { 0xa0ff0000, 0xa0ff0000 } );
	draw( "texldd", 0, lod, { 0.5, 0.5, 0.4, 0 }, one, 2 );
	// setp_gt p0, c0, c0.y; mov r0,c0; (p0) mov_sat r0,c0
	draw( "predication", 1, { 0xffff0300, 0x0301005e, 0xb00f1000, 0xa0e40000, 0xa0550000,
		0x02000001, 0x800f0000, 0xa0e40000, 0x13000001, 0x801f0000, 0xb0e41000, 0xa0e40000,
		0x02000001, 0x800f0800, 0x80e40000, 0xffff }, raw, { -2, 0.25, 1, 1 }, 0 );
	// defb b15, false; defi i15, 2, 1, 3, 0; if !b15; loop aL, i15; add r0,r0,c0
	draw( "static flow", 1, { 0xffff0300, 0x0200002f, 0xe00f080f, 0, 0x05000030, 0xf00f000f, 2, 1, 3, 0,
		0x02000001, 0x800f0000, 0xa0e40000, 0x01000028, 0xede4080f, 0x0200001b, 0xf0e40800, 0xf0e4000f,
		0x03000002, 0x800f0000, 0x80e40000, 0xa0e40000, 0x0000001d, 0x0000002b,
		0x02000001, 0x800f0800, 0x80e40000, 0xffff }, one, { 3, 3, 3, 3 }, 0 );
	draw( "vPos", 1, { 0xffff0300, 0x0200001f, 0x80000000, 0x90031000,
		0x02000001, 0x800f0800, 0x90441000, 0xffff }, one, zero, 0 );
	// Read v1 and v3 through aL. Only v3 carries COLOR0.
	draw( "relative input", 1, { 0xffff0300, 0x0200001f, 0x8000000a, 0x900f0003,
		0x05000030, 0xf00f000f, 2, 1, 2, 0, 0x0200001f, 0x80000005, 0x900f0001,
		0x02000001, 0x800f0000, 0xa0e40000, 0x0200001b, 0xf0e40800, 0xf0e4000f,
		0x04000002, 0x800f0000, 0x80e40000, 0x90e42000, 0xf0000800, 0x0000001d,
		0x02000001, 0x800f0800, 0x80e40000, 0xffff }, one, { 2, 2, 2, 2 }, 0 );
	const std::vector<uint32> copy = { 0xffff0300, 0x0200001f, 0x8000000a, 0x900f0000,
		0x02000001, 0x800f0800, 0x90e40000, 0xffff };
	clip = 1u << 5;
	draw( "clip plane 5", 1, copy, one, zero, 0 );
	clip = 0;
	if ( [device supportsFamily:MTLGPUFamilyApple1] )
	{
		blend = true;
		draw( "separate alpha", 1, copy, one, { 64/255.f, 32/255.f, 16/255.f, 127/255.f }, 0 );
		blend = false;
	}
	auto fetch = [&]( uint32 format, uint32 first, uint32 second, Pixel expected )
	{
		type = format + 1;
		Pixel data = {};
		memcpy( &data[0], &first, 4 );
		memcpy( &data[1], &second, 4 );
		draw( ( "D3DDECLTYPE " + std::to_string( format ) ).c_str(), 2, copy, data, expected, 0 );
	};
	fetch( 4, 0x80402010, 0, { 16/255.f, 32/255.f, 64/255.f, 128/255.f } );
	fetch( 5, 0x80402010, 0, { 16, 32, 64, 128 } );
	fetch( 6, 0xfffe0001, 0, { 1, -2, 0, 1 } );
	fetch( 7, 0xfffe0001, 0xfffc0003, { 1, -2, 3, -4 } );
	fetch( 8, 0x80402010, 0, { 16/255.f, 32/255.f, 64/255.f, 128/255.f } );
	fetch( 9, 0x80007fff, 0, { 1, -1, 0, 1 } );
	fetch( 10, 0x80007fff, 0x7fff8000, { 1, -1, -1, 1 } );
	fetch( 11, 0xffff0000, 0, { 0, 1, 0, 1 } );
	fetch( 12, 0xffff0000, 0x0000ffff, { 0, 1, 1, 0 } );
	fetch( 13, 0x3ff80007, 0, { 7, 512, 1023, 1 } );
	fetch( 14, 0x1ff803ff, 0, { -1/511.f, -1, 1, 1 } );
	fetch( 15, 0xc0003c00, 0, { 1, -2, 0, 1 } );
	fetch( 16, 0xc0003c00, 0xc4004200, { 1, -2, 3, -4 } );
	printf( "%d GPU tests, %d failed\n", tests, failed );
	return failed != 0;
}
