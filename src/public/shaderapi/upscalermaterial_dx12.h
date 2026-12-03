// Resource and constant layouts shared by client pass instances and their stdshader.
#pragma once

namespace UpscaleMaterialsDX12
{
enum Pass
{
	SmaaEdges, SmaaWeights, SmaaNeighborhood, SmaaTemporal, Taau, Depth, Motion, NrEncode, NrCompose,
	NrDownsample, NrDelta, NrAdd, RrGuides, Count
};

struct Layout
{
	const char *logical;
	int inputs, outputs, constants;
};

constexpr Layout kLayouts[Count] = {
	{ "upscale_smaa_edges_cs51", 1, 1, 1 },
	{ "upscale_smaa_weights_cs51", 3, 1, 3 },
	{ "upscale_smaa_neighborhood_cs51", 2, 1, 1 },
	{ "upscale_smaa_temporal_cs51", 3, 2, 3 },
	{ "upscale_taau_cs51", 4, 2, 4 },
	{ "upscale_depth_cs51", 1, 1, 2 },
	{ "upscale_motion_cs51", 1, 1, 2 },
	{ "upscale_nr_encode_cs51", 1, 1, 1 },
	{ "upscale_nr_compose_cs51", 3, 1, 4 },
	{ "upscale_nr_downsample_cs51", 1, 1, 1 },
	{ "upscale_nr_delta_cs51", 2, 1, 1 },
	{ "upscale_nr_add_cs51", 2, 1, 1 },
	{ "rr_guides_cs51", 5, 4, 4 }, // Raw trace is a scene binding, not a material texture.
};

constexpr const char *kInputVars[] = { "$input0", "$input1", "$input2", "$input3", "$input4" };
constexpr const char *kOutputVars[] = { "$output0", "$output1", "$output2", "$output3" };
constexpr const char *kConstantVars[] = { "$c0", "$c1", "$c2", "$c3" };
}
