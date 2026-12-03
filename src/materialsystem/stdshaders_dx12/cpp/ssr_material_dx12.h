// SSR material parameters shared by the client producer and native shader DLL.
#pragma once

namespace ssrdx12
{
enum Pass
{
	Depth,
	ReduceColor,
	Trace,
	RawTrace,
	SparseTrace,
	Resolve,
	Expand,
	Composite,
	PassCount,
};

struct PassDesc
{
	const char *material, *shader;
	int combo, inputs, outputs;
};
constexpr PassDesc kPasses[] = {
	{ "dx12/ssr_depth", "ssr_depth_cs51", 0, 1, 1 },
	{ "dx12/ssr_reduce_color", "ssr_reduce_color_cs51", 0, 1, 1 },
	{ "dx12/ssr_trace", "ssr_trace_cs51", 0, 8, 2 },
	{ "dx12/ssr_trace_raw", "ssr_trace_cs51", 1, 11, 1 },
	{ "dx12/ssr_trace_sparse", "ssr_trace_cs51", 2, 8, 2 },
	{ "dx12/ssr_resolve", "ssr_resolve_cs51", 0, 10, 2 },
	{ "dx12/ssr_rr_expand", "ssr_rr_expand_cs51", 0, 10, 1 },
	{ "dx12/ssr_composite", "ssr_composite_cs51", 0, 13, 3 },
};
static_assert( ARRAYSIZE( kPasses ) == PassCount, "SSR pass descriptors" );

constexpr int kMaxInputs = 13, kMaxOutputs = 3;

#define SSR_MATRIX_PARAMS( X ) \
	X( WORLD_TO_CLIP, worldToClip ) \
	X( CLIP_TO_WORLD, clipToWorld ) \
	X( PREV_WORLD_TO_CLIP, prevWorldToClip )

#define SSR_VECTOR_PARAMS( X ) \
	X( EYE, eye ) \
	X( FORWARD, forward ) \
	X( VIEWPORT, viewport ) \
	X( SIZES, sizes ) \
	X( TRACE, trace ) \
	X( CONTROL, control ) \
	X( MIP, mip ) \
	X( LIMITS, limits ) \
	X( TEMPORAL, temporal ) \
	X( RESOLVE, resolve ) \
	X( AMBIENT, ambient )

// Byte layout of ssr_common.hlsli. Integer lanes other than the full frame index fit exactly in a material vector.
struct alignas( 16 ) Constants
{
	float worldToClip[16], clipToWorld[16], prevWorldToClip[16];
	float eye[4], forward[4], viewport[4], sizes[4], trace[4];
	uint32 control[4], mip[4];
	float limits[4], temporal[4];
	uint32 resolve[4];
	float ambient[4];
};
static_assert( sizeof( Constants ) == 368, "SSR compute constants ABI" );

constexpr char kForwardColor[] = "DX12SSRForwardColor";
constexpr char kWaterColor[] = "DX12SSRWaterColor";
constexpr char kViewDepth[] = "DX12SSRViewDepth";
constexpr char kRawDelta[] = "DX12.SSR.RawDelta";
constexpr char kViewModelAO[] = "DX12GTAOViewModel";
}
