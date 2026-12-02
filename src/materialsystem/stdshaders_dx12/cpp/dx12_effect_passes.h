// Shared compute pass data for the client scheduler and the stock material adapters.
#pragma once

#include "../../mod_impl/imatgpu_dx12.h"
#include <math.h>
#include <string.h>

namespace DX12EffectPasses
{
struct Extent
{
	uint32 width, height;
};

inline constexpr bool operator==( Extent a, Extent b )
{
	return a.width == b.width && a.height == b.height;
}

inline constexpr GroupCount Groups( Extent size, uint32 x, uint32 y )
{
	return { ( size.width + x - 1 ) / x, ( size.height + y - 1 ) / y, 1 };
}

inline constexpr Extent MipExtent( Extent size, uint32 mip )
{
	const uint32 width = size.width >> mip, height = size.height >> mip;
	return { width ? width : 1u, height ? height : 1u };
}

inline Extent GtaoExtent( Extent full, float scale )
{
	// Full extents are positive, and GTAO's minimum scale is 0.25.
	return { static_cast<uint32>( ceilf( static_cast<float>( full.width ) * scale ) ),
		static_cast<uint32>( ceilf( static_cast<float>( full.height ) * scale ) ) };
}

struct Combo
{
	const char *name;
	int staticIndex;
	int dynamicIndex;
};

enum GtaoShader
{
	GtaoPrefilter = 0, GtaoViewDepth = 2, GtaoMain = 4, GtaoDenoise = 5, GtaoTemporal = 7, GtaoPassCount,
};
constexpr uint32 kGtaoDepthMipLevels = 5;

struct GtaoLayout
{
	Extent full;
	Extent ao;
	GroupCount prefilter, viewDepth, main, denoise;
};

inline constexpr GtaoLayout MakeGtaoLayout( Extent full, Extent ao )
{
	return { full, ao, Groups( ao, 16, 16 ), Groups( full, 8, 8 ), Groups( ao, 8, 8 ), Groups( ao, 16, 8 ) };
}

// GtaoParams : register( b0, space1 ) in gtao_common.hlsli.
struct GtaoConstantsDX12
{
	int32 viewportSize[2];
	float viewportPixelSize[2];
	float depthUnpackConsts[2];
	float cameraTanHalfFOV[2];
	float ndcToViewMul[2];
	float ndcToViewAdd[2];
	float ndcToViewMulXPixelSize[2];
	float effectRadius, effectFalloffRange, radiusMultiplier, finalValuePower;
	float denoiseBlurBeta, sampleDistributionPower, thinOccluderCompensation, depthMIPSamplingOffset;
	int32 noiseIndex, sliceCount, stepsPerSlice, denoiseFinal;
	int32 sceneOrigin[2];
	float depthScale[2];
	float pad[2];
	float viewModelDepth[4];
};

struct GtaoTemporalConstantsDX12
{
	float prevWorldToClip[16];
	float clipToWorld[16];
	float temporalParams[4];
	float temporalViewport[4];
	float temporalOriginScale[4];
	float temporalDepth[4];
};

// The projection rows supply both jittered view reconstruction and the depth unpack coefficients.
struct GtaoProjection
{
	float xx, yy, xz, yz, zz, zw, wz;
};

inline GtaoConstantsDX12 MakeGtaoConstants( const GtaoLayout &layout, GtaoProjection projection, float radius,
	float power, int noise, int slices, int steps, int x, int y, const float ( &viewModelDepth )[4] )
{
	const auto ao = layout.ao;
	const float mulX = -projection.wz / projection.xx, mulY = -projection.wz / projection.yy;
	const float addX = projection.xz / projection.xx, addY = projection.yz / projection.yy;
	const float ndcX = 2.f * mulX, ndcY = -2.f * mulY;
	const float width = static_cast<float>( ao.width ), height = static_cast<float>( ao.height );
	return {
		{ static_cast<int32>( ao.width ), static_cast<int32>( ao.height ) }, { 1.f / width, 1.f / height },
		{ projection.zw / projection.wz, projection.zz / projection.wz },
		{ 1.f / fabsf( projection.xx ), 1.f / fabsf( projection.yy ) },
		{ ndcX, ndcY }, { addX - mulX, mulY + addY }, { ndcX / width, ndcY / height },
		radius, 0.615f, 1.457f, power, 1e4f, 2.f, 0.f, 3.30f,
		noise, slices, steps, 0, { x, y },
		{ static_cast<float>( layout.full.width ) / width, static_cast<float>( layout.full.height ) / height },
		{}, { viewModelDepth[0], viewModelDepth[1], viewModelDepth[2], viewModelDepth[3] },
	};
}

inline GtaoConstantsDX12 MakeGtaoFullConstants( GtaoConstantsDX12 constants, Extent full )
{
	const float w = static_cast<float>( full.width ), h = static_cast<float>( full.height );
	constants.viewportSize[0] = static_cast<int32>( full.width );
	constants.viewportSize[1] = static_cast<int32>( full.height );
	constants.viewportPixelSize[0] = 1.f / w;
	constants.viewportPixelSize[1] = 1.f / h;
	constants.ndcToViewMulXPixelSize[0] = constants.ndcToViewMul[0] / w;
	constants.ndcToViewMulXPixelSize[1] = constants.ndcToViewMul[1] / h;
	constants.depthScale[0] = constants.depthScale[1] = 1.f;
	return constants;
}

inline GtaoTemporalConstantsDX12 MakeGtaoTemporalConstants( const GtaoLayout &layout, const GtaoConstantsDX12 &ao,
	const float *previousWorldToClip, const float *clipToWorld, bool historyValid, bool motionValid, float weight )
{
	GtaoTemporalConstantsDX12 constants;
	memcpy( constants.prevWorldToClip, previousWorldToClip, sizeof( constants.prevWorldToClip ) );
	memcpy( constants.clipToWorld, clipToWorld, sizeof( constants.clipToWorld ) );
	constants.temporalParams[0] = historyValid ? 1.f : 0.f;
	constants.temporalParams[1] = motionValid ? 1.f : 0.f;
	constants.temporalParams[2] = weight;
	constants.temporalParams[3] = ao.depthUnpackConsts[0];
	constants.temporalViewport[0] = static_cast<float>( layout.ao.width );
	constants.temporalViewport[1] = static_cast<float>( layout.ao.height );
	constants.temporalViewport[2] = static_cast<float>( layout.full.width );
	constants.temporalViewport[3] = static_cast<float>( layout.full.height );
	constants.temporalOriginScale[0] = static_cast<float>( ao.sceneOrigin[0] );
	constants.temporalOriginScale[1] = static_cast<float>( ao.sceneOrigin[1] );
	constants.temporalOriginScale[2] = ao.depthScale[0];
	constants.temporalOriginScale[3] = ao.depthScale[1];
	constants.temporalDepth[0] = ao.depthUnpackConsts[1];
	constants.temporalDepth[1] = constants.temporalDepth[2] = constants.temporalDepth[3] = 0.f;
	return constants;
}

inline void SetGtaoDenoiseFinal( GtaoConstantsDX12 &constants, bool final )
{
	constants.denoiseFinal = final;
	constants.denoiseBlurBeta = final ? 1.2f : 1e4f;
}

static_assert( sizeof( GtaoConstantsDX12 ) == 144 && sizeof( GtaoTemporalConstantsDX12 ) == 192, "GTAO cbuffers" );

// Material vectors carry numeric values. Encode the integer cbuffer lanes without passing denormal float bit patterns.
inline void PackGtaoMaterialConstants( const GtaoConstantsDX12 &constants, float ( &rows )[9][4] )
{
	memcpy( rows, &constants, sizeof( rows ) );
	rows[0][0] = static_cast<float>( constants.viewportSize[0] );
	rows[0][1] = static_cast<float>( constants.viewportSize[1] );
	rows[5][2] = static_cast<float>( constants.noiseIndex );
	rows[5][3] = static_cast<float>( constants.sliceCount );
	rows[6][0] = static_cast<float>( constants.stepsPerSlice );
	rows[6][1] = static_cast<float>( constants.denoiseFinal );
	rows[6][2] = static_cast<float>( constants.sceneOrigin[0] );
	rows[6][3] = static_cast<float>( constants.sceneOrigin[1] );
}

inline GtaoConstantsDX12 UnpackGtaoMaterialConstants( const float ( &rows )[9][4] )
{
	GtaoConstantsDX12 constants;
	memcpy( &constants, rows, sizeof( rows ) );
	constants.viewportSize[0] = static_cast<int32>( rows[0][0] );
	constants.viewportSize[1] = static_cast<int32>( rows[0][1] );
	constants.noiseIndex = static_cast<int32>( rows[5][2] );
	constants.sliceCount = static_cast<int32>( rows[5][3] );
	constants.stepsPerSlice = static_cast<int32>( rows[6][0] );
	constants.denoiseFinal = static_cast<int32>( rows[6][1] );
	constants.sceneOrigin[0] = static_cast<int32>( rows[6][2] );
	constants.sceneOrigin[1] = static_cast<int32>( rows[6][3] );
	return constants;
}

// PostConstants : register( b0, space1 ) in postfx_common.hlsli.
struct PostConstantsDX12
{
	uint32 srcWidth, srcHeight, dstWidth, dstHeight;
	float texelX, texelY, p0, p1;
	float p2, pad0, pad1, pad2;
};
static_assert( sizeof( PostConstantsDX12 ) == 48 );

enum PostPass : int
{
	PostDownsample, PostUpsample, PostFlareThreshold, PostFlare, PostKawaseDown, PostKawaseUp,
	PostGlare, PostBloomFirst, PostGlareReduce, PostAwb, PostJpeg, PostDof, PostDofMSAA, PostPassCount
};

constexpr Combo kPostShaders[PostPassCount] = {
	{ "postfx_downsample_cs51", 0, 0 }, { "postfx_upsample_cs51", 0, 0 }, { "postfx_downsample_cs51", 1, 0 },
	{ "postfx_flare_cs51", 0, 0 }, { "postfx_kawase_down_cs51", 0, 0 }, { "postfx_kawase_up_cs51", 0, 0 },
	{ "postfx_glare_cs51", 0, 0 }, { "postfx_downsample_cs51", 2, 0 }, { "postfx_glare_cs51", 1, 0 },
	{ "postfx_glare_cs51", 2, 0 }, { "postfx_jpeg_cs51", 0, 0 }, { "postfx_dof_input_cs51", 0, 0 },
	{ "postfx_dof_input_cs51", 1, 0 },
};

inline constexpr GroupCount PostGroups( int pass, Extent destination )
{
	if ( pass == PostGlareReduce )
		return { destination.width, destination.height, 1 };
	const uint32 side = pass == PostJpeg ? 16 : 8;
	return Groups( destination, side, side );
}

inline constexpr bool PostUsesSource2( int pass, float p1 )
{
	return pass == PostUpsample || pass == PostGlare || pass == PostAwb || ( pass == PostKawaseDown && p1 > 0.f );
}

inline constexpr bool PostUsesParams1( int pass )
{
	return pass == PostBloomFirst || pass == PostAwb || pass == PostJpeg || pass == PostDof;
}

inline PostConstantsDX12 MakePostConstants( int pass, Extent source, Extent destination, float texelScale,
	float p0, float p1, const float *params1 = nullptr, const float *params0 = nullptr )
{
	PostConstantsDX12 constants = { source.width, source.height, destination.width, destination.height,
		texelScale / static_cast<float>( source.width ), texelScale / static_cast<float>( source.height ),
		p0, p1, params1 ? params1[0] : 0.f, 0.f, 0.f, 0.f };
	if ( params0 )
	{
		constants.texelX = params0[0];
		constants.texelY = params0[1];
		constants.p0 = params0[2];
		constants.p1 = params0[3];
	}
	if ( params1 && PostUsesParams1( pass ) )
	{
		constants.pad0 = params1[1];
		constants.pad1 = params1[2];
		constants.pad2 = params1[3];
	}
	return constants;
}

struct MotionTileReduceConstantsDX12
{
	uint32 m_nVelocitySize[2];
	uint32 m_nTileCount[2];
};

struct MotionTileDilateConstantsDX12
{
	uint32 m_nVelocitySize[2];
	uint32 m_nTileCount[2];
	float m_flSearchRadius;
	float m_flPad[3];
};

static_assert( sizeof( MotionTileReduceConstantsDX12 ) == 16 && sizeof( MotionTileDilateConstantsDX12 ) == 32,
	"motion tile cbuffers" );

constexpr Combo kMotionTileShaders[] = {
	{ "motion_blur_tile_cs51", 0, 0 }, { "motion_blur_tile_dilate_cs51", 0, 0 },
};

struct MotionTileLayout
{
	MotionTileReduceConstantsDX12 constants;
	GroupCount reduce, dilate;
};

inline constexpr MotionTileLayout MakeMotionTileLayout( Extent velocity )
{
	const GroupCount reduce = Groups( velocity, 16, 16 );
	return { { { velocity.width, velocity.height }, { reduce.x, reduce.y } }, reduce,
		Groups( { reduce.x, reduce.y }, 8, 8 ) };
}

inline constexpr MotionTileDilateConstantsDX12 MakeMotionTileDilate( const MotionTileLayout &layout, float radius )
{
	const auto &c = layout.constants;
	return { { c.m_nVelocitySize[0], c.m_nVelocitySize[1] }, { c.m_nTileCount[0], c.m_nTileCount[1] }, radius, {} };
}

inline constexpr ComputeView Texture( ITexture *texture, uint32 mip = 0, uint32 count = 1 )
{
	return texture ? ComputeView{ ComputeView::Kind::Texture, { { texture, mip, count, false } } } : ComputeView{};
}

template <class Constants, size_t NSrv, size_t NUav>
inline void Dispatch( IMatRenderContextDX12 &context, IComputeShader *shader, const Constants &constants,
	GroupCount groups, const ComputeView ( &srvs )[NSrv], const ComputeView ( &uavs )[NUav] )
{
	static_assert( NSrv <= ComputeBindings::kMaxSRVs && NUav <= ComputeBindings::kMaxUAVs, "effect bindings" );
	context.Dispatch( shader, { srvs, uavs, NSrv, NUav }, { &constants, sizeof( constants ) }, groups );
}

template <size_t N>
inline bool Load( IMaterialSystemDX12 &system, IComputeShader *( &shaders )[N], const Combo ( &combos )[N] )
{
	bool ready = true;
	for ( size_t i = 0; i < N; ++i )
	{
		const Combo &combo = combos[i];
		shaders[i] = system.LoadComputeShader( combo.name, combo.staticIndex, combo.dynamicIndex );
		ready &= shaders[i] != nullptr;
	}
	return ready;
}

template <size_t N>
inline void Release( IComputeShader *( &shaders )[N] )
{
	for ( IComputeShader *&shader : shaders )
	{
		if ( shader )
			shader->Release();
		shader = nullptr;
	}
}
}
