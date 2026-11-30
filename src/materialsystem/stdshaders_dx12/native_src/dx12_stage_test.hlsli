// Read the same VS float register through the geometry, hull and domain root parameters.
cbuffer DX12ExtraStageVertexConstants : register( b0, space0 )
{
	float4 stageConstants : packoffset( c48 );
};

struct StageTestControlPoint
{
	float2 position : TEXCOORD0;
};

struct StageTestPatchFactors
{
	float edge[3] : SV_TessFactor;
	float inside : SV_InsideTessFactor;
};
