// The colour signature exports only the RTV slots attached by the selected draw profile.
#ifndef PBR_OUTPUTS_HLSLI
#define PBR_OUTPUTS_HLSLI

#ifndef PBR_RTV_MASK
#define PBR_RTV_MASK 0xff
#endif

// The response attachment is only bound during the opaque SSR capture.
#define PBR_WRITES_SSR_PAYLOAD ( PBR_RTV_MASK & 0x10 )
// Response-only opaque writers have no environment or direct-specular output.
#define PBR_RESPONSE_ONLY ( PBR_WRITES_SSR_PAYLOAD && !( PBR_RTV_MASK & 0x08 ) )

// Depth-only draws return void rather than using this colour signature.
struct PBR_PSOut
{
	float4 color : SV_Target0;
#if PBR_RTV_MASK & 0x02
	float2 normal : SV_Target1;
#endif
#if PBR_RTV_MASK & 0x04
	float4 spec : SV_Target2;
#endif
#if PBR_RTV_MASK & 0x08
	float4 environment : SV_Target3;
#endif
#if PBR_WRITES_SSR_PAYLOAD
	float4 response : SV_Target4;
#endif
#if PBR_RTV_MASK & 0x20
	float4 specular : SV_Target5;
#endif
#if PBR_RTV_MASK & 0x40
	float distance : SV_Target6;
#endif
#if PBR_RTV_MASK & 0x80
	float4 albedo : SV_Target7;
#endif
};

#endif
