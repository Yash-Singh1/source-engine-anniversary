// Offline D3D9 bytecode -> GLSL -> MSL -> Metal library and shader pair checks.
#import <Metal/Metal.h>
#define DONT_DEFINE_BOOL
#include <atomic>
#include <thread>
#include <cstdio>
#include "../glsltomsl.h"
#include "tier1/utlbuffer.h"
#include "../mtltranslation.h"

struct Shader
{
	std::string label;
	std::vector<uint32> tokens;
	uint32 centroid = 0;
	bool paired = false;
	id<MTLLibrary> library = nil;
	MSLShaderInfo info;
};

struct Pair { uint32 vs, ps; };

static bool Translate( Shader &job, std::string *msl, std::string *error )
{
	static thread_local D3DToGL translator;
	const bool vertex = ( job.tokens[0] >> 16 ) == 0xfffe;

	CUtlBuffer buf( 3000, 500000, CUtlBuffer::TEXT_BUFFER );
	bool vs = false;
	if ( translator.TranslateShader( job.tokens.data(), &buf, &vs, MtlTranslationOptions( vertex ),
		0, job.centroid, nullptr ) != DISASM_OK || vs != vertex )
	{
		*error = "D3D9 translation failed";
		return false;
	}
	return GLSLToMSL( (const char *)buf.Base(), vertex, msl, error, &job.info );
}

static id<MTLRenderPipelineState> Pipeline( id<MTLDevice> device, const Shader &vs, const Shader &ps, NSError **error,
	uint32 depthMask = 0, bool blend = false, MTLPrimitiveTopologyClass topology = MTLPrimitiveTopologyClassUnspecified )
{
	if ( !vs.library || !ps.library )
		return nil;
	MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
	uint32 mode = blend ? 2 : 0;
	[cv setConstantValue:&depthMask type:MTLDataTypeUInt atIndex:120];
	bool off = false;
	[cv setConstantValue:&mode type:MTLDataTypeUInt atIndex:0];
	for ( int i = 1; i <= 4; i++ )
		[cv setConstantValue:( i == 1 ? &blend : &off ) type:MTLDataTypeBool atIndex:i];
	for ( uint32 mask = ps.info.varyingMask & ~vs.info.varyingMask; mask; mask &= mask - 1 )
		[cv setConstantValue:&off type:MTLDataTypeBool atIndex:96 + __builtin_ctz( mask )];
	MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
	desc.inputPrimitiveTopology = topology;
	MTLFunctionConstantValues *vertexConstants = [MTLFunctionConstantValues new];
	const bool points = topology == MTLPrimitiveTopologyClassPoint;
	[vertexConstants setConstantValue:&points type:MTLDataTypeBool atIndex:5];
	desc.vertexFunction = [vs.library newFunctionWithName:@"togl_main" constantValues:vertexConstants error:error];
	desc.fragmentFunction = [ps.library newFunctionWithName:@"togl_main" constantValues:cv error:error];
	if ( !desc.vertexFunction || !desc.fragmentFunction )
		return nil;
	for ( int i = 0; i < 4; i++ )
		if ( ( ps.info.fragDataMask | 1u ) & ( 1u << i ) )
			desc.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA32Float;
	if ( ps.info.writesDepth )
		desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
	return [device newRenderPipelineStateWithDescriptor:desc error:error];
}

template <typename Func>
static void Parallel( size_t count, Func fn )
{
	std::atomic<size_t> next( 0 );
	std::vector<std::thread> workers;
	const int n = 2;
	for ( int k = 0; k < n; k++ )
		workers.emplace_back( [&] {
			for ( size_t i; ( i = next++ ) < count; )
			{
				@autoreleasepool { fn( i ); }
				if ( i && i % ( count > 10000 ? 10000 : 250 ) == 0 )
					fprintf( stderr, "%zu/%zu\n", i, count );
			}
		} );
	for ( auto &worker : workers )
		worker.join();
}

#include "numeric.h"

int main( int argc, char **argv )
{
	@autoreleasepool
	{
		bool translateOnly = argc > 1 && !strcmp( argv[1], "--translate-only" );
		id<MTLDevice> device = MTLCreateSystemDefaultDevice();
		if ( !device && !translateOnly )
		{
			fprintf( stderr, "No Metal device\n" );
			return 2;
		}
		MTLCompileOptions *opts = [MTLCompileOptions new];
		opts.preserveInvariance = YES;
		if ( ![device supportsFamily:MTLGPUFamilyApple1] )
			opts.preprocessorMacros = @{ @"TOGL_FBFETCH" : @0 };

		if ( argc > 1 && !strcmp( argv[1], "--numeric" ) )
			return Numeric( device, opts );

		std::vector<Shader> shaders;
		std::vector<Pair> pairs;
		uint32 header[3];
		while ( fread( header, sizeof( header ), 1, stdin ) == 1 && header[0] )
		{
			Shader s;
			s.centroid = header[2];
			s.label.resize( header[0] );
			s.tokens.resize( header[1] / 4 );
			if ( header[1] % 4 || s.tokens.empty() || !fread( &s.label[0], header[0], 1, stdin ) ||
				!fread( s.tokens.data(), header[1], 1, stdin ) || s.tokens.back() != 0xffff )
				return 2;
			shaders.push_back( std::move( s ) );
		}
		Pair p;
		while ( fread( &p, sizeof( p ), 1, stdin ) == 1 )
		{
			shaders.at( p.vs ).paired = shaders.at( p.ps ).paired = true;
			pairs.push_back( p );
		}

		std::atomic<int> translated( 0 ), compiled( 0 ), failed( 0 ), linked( 0 );
		Parallel( shaders.size(), [&]( size_t i ) {
			Shader &s = shaders[i];
			std::string msl, error;
			if ( Translate( s, &msl, &error ) )
			{
				translated++;
				if ( translateOnly )
					return;
				NSError *err = nil;
				id<MTLLibrary> library = [device newLibraryWithSource:[NSString stringWithUTF8String:msl.c_str()] options:opts error:&err];
				if ( library )
				{
					if ( s.paired )
						s.library = library;
					compiled++;
					return;
				}
				error = err.localizedDescription.UTF8String;
			}
			failed++;
			fprintf( stderr, "%s: %s\n", s.label.c_str(), error.c_str() );
		} );
		if ( !translateOnly )
			Parallel( pairs.size(), [&]( size_t i ) {
				const Shader &vs = shaders[pairs[i].vs], &ps = shaders[pairs[i].ps];
				NSError *err = nil;
				if ( Pipeline( device, vs, ps, &err ) )
					linked++;
				else
					fprintf( stderr, "Pair %s / %s: %s\n", vs.label.c_str(), ps.label.c_str(), err.localizedDescription.UTF8String );
			} );
		printf( "%zu unique, %d translated, %d compiled, %d failed, %d/%zu pairs linked\n",
			shaders.size(), translated.load(), compiled.load(), failed.load(), linked.load(), pairs.size() );
		return failed || ( !translateOnly && linked != pairs.size() ) || shaders.empty();
	}
}
