//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Runtime reflection checks for the native shader lighting ABI.
//
//=============================================================================//
#include "lighting_dx12.h"
#include "shader_reflect_dx12.h"
#include "native_engine_cbuffers_dx12.h"
#include "tier1/strtools.h"
#include "tier1/utlstring.h"
#include <wrl/client.h>

namespace shaderapidx12
{

// Element struct of a structured-buffer binding (a single struct, not an array); null when the reflection shape is unexpected.
static ID3D12ShaderReflectionType *StructuredElementType( ID3D12ShaderReflection *reflection, const D3D12_SHADER_INPUT_BIND_DESC &binding, D3D12_SHADER_TYPE_DESC &type )
{
	auto *buffer = reflection->GetConstantBufferByName( binding.Name );
	D3D12_SHADER_BUFFER_DESC bd{};
	if ( !buffer || FAILED( buffer->GetDesc( &bd ) ) || bd.Type != D3D_CT_RESOURCE_BIND_INFO || bd.Variables != 1 )
		return nullptr;
	auto *element = buffer->GetVariableByIndex( 0 );
	auto *elementType = element ? element->GetType() : nullptr;
	return elementType && SUCCEEDED( elementType->GetDesc( &type ) ) && !type.Elements ? elementType : nullptr;
}

// Matches the authored layout, including row-major matrices and arrays.
static bool MatchStructuredMembers( ID3D12ShaderReflectionType *elementType, const D3D12_SHADER_TYPE_DESC &type, const char *typeName,
	const dx12native::LightingStructuredMemberDX12 *members, UINT memberCount )
{
	if ( type.Class != D3D_SVC_STRUCT || !type.Name || V_strcmp( type.Name, typeName ) || type.Members != memberCount )
		return false;
	for ( UINT member = 0; member < memberCount; ++member )
	{
		const auto &expected = members[member];
		const char *name = elementType->GetMemberTypeName( member );
		auto *memberType = elementType->GetMemberTypeByIndex( member );
		D3D12_SHADER_TYPE_DESC memberDesc{};
		if ( !name || V_strcmp( name, expected.name ) || !memberType ||
		     FAILED( memberType->GetDesc( &memberDesc ) ) || memberDesc.Offset != expected.offset ||
		     UINT( memberDesc.Class ) != expected.valueClass || UINT( memberDesc.Type ) != expected.scalarType ||
		     memberDesc.Rows != expected.rows || memberDesc.Columns != expected.columns ||
		     memberDesc.Elements != expected.elements )
			return false;
	}
	return true;
}

static bool ValidateLightingStructuredType( ID3D12ShaderReflection *reflection, const D3D12_SHADER_INPUT_BIND_DESC &binding )
{
	D3D12_SHADER_TYPE_DESC type{};
	auto *elementType = StructuredElementType( reflection, binding, type );
	if ( !elementType )
		return false;
	if ( binding.BindPoint == DX12_LIGHTING_T_LIGHTS )
		return MatchStructuredMembers( elementType, type, "RuntimeShadowLightGpu", dx12native::kRuntimeShadowLightGpuMembers, UINT( ARRAYSIZE( dx12native::kRuntimeShadowLightGpuMembers ) ) );
	if ( binding.BindPoint == DX12_LIGHTING_T_PROP_TRIANGLES )
		return MatchStructuredMembers( elementType, type, "DX12StaticPropTriangleGpu", dx12native::kDX12StaticPropTriangleGpuMembers, UINT( ARRAYSIZE( dx12native::kDX12StaticPropTriangleGpuMembers ) ) );
	const UINT columns = binding.BindPoint == DX12_LIGHTING_T_TILE_RANGES ? 2 :
		binding.BindPoint == DX12_LIGHTING_T_VISIBILITY_FACES || binding.BindPoint == DX12_LIGHTING_T_VISIBILITY_ENTRIES || binding.BindPoint == DX12_LIGHTING_T_PROP_MESHES || binding.BindPoint == DX12_LIGHTING_T_TILE_SPECULAR ? 4 : 1;
	return type.Type == D3D_SVT_UINT && type.Rows == 1 && type.Columns == columns &&
	       type.Class == ( columns > 1 ? D3D_SVC_VECTOR : D3D_SVC_SCALAR );
}

// Space 5 (PBR projected lights, pixel stage): every retained binding must be exactly the declared register, count and
// type; unused resources may be absent, and no cbuffer exists in this space. pbrSeen collects one bit per resource.
static bool ValidatePbrSpotBinding( ID3D12ShaderReflection *reflection, const D3D12_SHADER_INPUT_BIND_DESC &binding, unsigned &pbrSeen )
{
	unsigned bit = 0;
	bool valid = false;
	if ( !V_strcmp( binding.Name, "g_ProjectedLights" ) )
	{
		bit = 1;
		D3D12_SHADER_TYPE_DESC type{};
		auto *elementType = StructuredElementType( reflection, binding, type );
		valid = binding.Type == D3D_SIT_STRUCTURED && binding.Dimension == D3D_SRV_DIMENSION_BUFFER && binding.BindPoint == DX12_PBR_T_LIGHTS &&
		        binding.BindCount == 1 && binding.NumSamples == sizeof( DX12ProjectedLightDesc ) && elementType &&
		        MatchStructuredMembers( elementType, type, "PBRSpotGpu", dx12native::kPBRSpotGpuMembers, UINT( ARRAYSIZE( dx12native::kPBRSpotGpuMembers ) ) );
	}
	else if ( !V_strcmp( binding.Name, "g_ProjectedCookies" ) || !V_strcmp( binding.Name, "g_ProjectedDepth" ) )
	{
		const bool depth = !V_strcmp( binding.Name, "g_ProjectedDepth" );
		bit = depth ? 4 : 2;
		valid = binding.Type == D3D_SIT_TEXTURE && binding.Dimension == D3D_SRV_DIMENSION_TEXTURE2D && binding.ReturnType == D3D_RETURN_TYPE_FLOAT &&
		        binding.BindPoint == UINT( depth ? DX12_PBR_T_DEPTH_FIRST : DX12_PBR_T_COOKIE_FIRST ) && binding.BindCount == DX12_PBR_MAX_PROJECTED_LIGHTS &&
		        ( binding.uFlags & D3D_SIF_TEXTURE_COMPONENTS ) == ( depth ? 0u : UINT( D3D_SIF_TEXTURE_COMPONENTS ) );
	}
	else if ( !V_strcmp( binding.Name, "g_CookieSampler" ) || !V_strcmp( binding.Name, "g_ProjectedCmpSampler" ) )
	{
		const bool comparison = !V_strcmp( binding.Name, "g_ProjectedCmpSampler" );
		bit = comparison ? 16 : 8;
		valid = binding.Type == D3D_SIT_SAMPLER && binding.BindPoint == UINT( comparison ? DX12_PBR_S_COMPARISON : DX12_PBR_S_LINEAR ) &&
		        binding.BindCount == 1 && ( ( binding.uFlags & D3D_SIF_COMPARISON_SAMPLER ) != 0 ) == comparison;
	}
	if ( !valid || ( pbrSeen & bit ) )
		return false;
	pbrSeen |= bit;
	return true;
}

// Space 4 (ambient probes, pixel stage): the DX12ProbeConstantsV1 block at b0, ProbeIndirection t0 (Texture3D<uint>), ProbeDC t1
// (float3), ProbeBands t2..t7 (array of six float4), ProbeValidity t8 (float), ProbeFreeDistance t9 (uint) and the non-comparison
// sampler ProbeLinear s0. Unused textures may be absent, but every retained binding must match exactly. probeSeen collects one bit per name.
static bool ValidateProbeBinding( ID3D12ShaderReflection *reflection, const D3D12_SHADER_INPUT_BIND_DESC &binding, unsigned &probeSeen )
{
	struct Texture
	{
		const char *name;
		UINT reg, count, components;
		D3D_RESOURCE_RETURN_TYPE returnType;
	};
	static const Texture textures[] = {
		{ "ProbeIndirection", DX12_PROBE_T_INDIRECTION, 1, 1, D3D_RETURN_TYPE_UINT },
		{ "ProbeDC", DX12_PROBE_T_DC, 1, 3, D3D_RETURN_TYPE_FLOAT },
		{ "ProbeBands", DX12_PROBE_T_BANDS_FIRST, DX12_PROBE_T_VALIDITY - DX12_PROBE_T_BANDS_FIRST, 4, D3D_RETURN_TYPE_FLOAT },
		{ "ProbeValidity", DX12_PROBE_T_VALIDITY, 1, 1, D3D_RETURN_TYPE_FLOAT },
		{ "ProbeFreeDistance", DX12_PROBE_T_FREE_DISTANCE, 1, 1, D3D_RETURN_TYPE_UINT },
	};
	unsigned bit = 0;
	bool valid = false;
	if ( !V_strcmp( binding.Name, "DX12ProbeConstantsV1" ) )
	{
		bit = 1;
		const dx12native::EngineCBufferLayoutDX12 &layout = dx12native::kProbeCBufferLayouts[0];
		auto *buffer = reflection->GetConstantBufferByName( binding.Name );
		D3D12_SHADER_BUFFER_DESC bd{};
		valid = binding.Type == D3D_SIT_CBUFFER && binding.BindPoint == layout.shaderRegister && binding.BindCount == 1 &&
		        buffer && SUCCEEDED( buffer->GetDesc( &bd ) ) && bd.Type == D3D_CT_CBUFFER && bd.Size == layout.byteSize && bd.Variables == layout.memberCount;
		for ( UINT member = 0; valid && member < layout.memberCount; ++member )
		{
			// cProbeOrigin and cProbeAtlas are float4, cProbeBricks and cProbeAtlasBricks uint4.
			D3D12_SHADER_VARIABLE_DESC vd{};
			D3D12_SHADER_TYPE_DESC type{};
			auto *variable = buffer->GetVariableByIndex( member );
			valid = variable && SUCCEEDED( variable->GetDesc( &vd ) ) && vd.Name && !V_strcmp( vd.Name, layout.members[member].name ) &&
			        vd.StartOffset == layout.members[member].offset && vd.Size == layout.members[member].size &&
			        variable->GetType() && SUCCEEDED( variable->GetType()->GetDesc( &type ) ) && type.Class == D3D_SVC_VECTOR &&
			        type.Rows == 1 && type.Columns == 4 && !type.Elements && type.Type == ( member & 1 ? D3D_SVT_UINT : D3D_SVT_FLOAT );
		}
	}
	else if ( !V_strcmp( binding.Name, "ProbeLinear" ) )
	{
		bit = 1u << 6;
		valid = binding.Type == D3D_SIT_SAMPLER && binding.BindPoint == DX12_PROBE_S_LINEAR && binding.BindCount == 1 &&
		        !( binding.uFlags & D3D_SIF_COMPARISON_SAMPLER );
	}
	else
	{
		for ( unsigned i = 0; i < ARRAYSIZE( textures ); ++i )
			if ( !V_strcmp( binding.Name, textures[i].name ) )
			{
				bit = 2u << i;
				valid = binding.Type == D3D_SIT_TEXTURE && binding.Dimension == D3D_SRV_DIMENSION_TEXTURE3D &&
				        binding.ReturnType == textures[i].returnType && binding.BindPoint == textures[i].reg &&
				        binding.BindCount == textures[i].count &&
				        ( binding.uFlags & D3D_SIF_TEXTURE_COMPONENTS ) == ( ( textures[i].components - 1 ) << 2 );
			}
	}
	if ( !valid || ( probeSeen & bit ) )
		return false;
	probeSeen |= bit;
	return true;
}

// Space 6 (screen-space effects, pixel stage): cbuffer DX12ScreenSpaceView b0 (272 B, 11 members), cbuffer DX12Volumetric b1
// (80 B, 5 members), cbuffer DX12ShadowSkyClip b2 (16 B, 1 member), g_ScreenContactShadow t0 / g_ScreenSceneDepth t2 /
// g_ShadowSkyClip t4 / g_ScreenSSRDepth t6 / g_ScreenAO t7 / g_ScreenLocalContact0..3 t8..t11 (Texture2D<float>),
// g_ScreenSceneDepthMS t3 (Texture2DMS<float>) and g_ScreenSSRScene t5 (Texture2D<float4>). Private contact depth is
// compute-only; t1 and unknown space-6 resources are rejected. screenSeen collects one bit per name.
static bool ValidateScreenSpaceBinding( ID3D12ShaderReflection *reflection, const D3D12_SHADER_INPUT_BIND_DESC &binding, unsigned &screenSeen )
{
	struct Block
	{
		const char *name;
		UINT reg, size, members;
		const char *memberNames[11];
		UINT memberSizes[11];
	};
	static const Block blocks[] = {
		{ "DX12ScreenSpaceView", DX12_SCREENSPACE_B_VIEW, 272, 11,
		  { "cScreenWorldToClip", "cScreenClipToWorld", "cScreenEyeLength", "cScreenForwardThickness", "cScreenViewport", "cScreenControl", "cScreenDepth",
		    "cScreenContactParams", "cScreenContactDepth", "cScreenContactLights", "cScreenContactControl" },
		  { 64, 64, 16, 16, 16, 16, 16, 16, 16, 16, 16 } },
		{ "DX12Volumetric", DX12_SCREENSPACE_B_VOLUMETRIC, 80, 5,
		  { "cVolumeMedium", "cVolumeSunMedium", "cVolumeBeamMedium", "cVolumeControl", "cVolumeOutputScale" },
		  { 16, 16, 16, 16, 16 } },
		{ "DX12ShadowSkyClip", DX12_SCREENSPACE_B_SHADOW_SKY_CLIP, 16, 1,
		  { "cShadowSkyClip" },
		  { 16 } },
	};
	struct Texture
	{
		const char *name;
		UINT reg;
		D3D_SRV_DIMENSION dimension;
		UINT components; // D3D_SIF_TEXTURE_COMPONENTS bits: 0 for float, all for float4
	};
	static const Texture textures[] = {
		{ "g_ScreenContactShadow", 0, D3D_SRV_DIMENSION_TEXTURE2D, 0 },
		{ "g_ScreenSceneDepth", 2, D3D_SRV_DIMENSION_TEXTURE2D, 0 },
		{ "g_ScreenSceneDepthMS", 3, D3D_SRV_DIMENSION_TEXTURE2DMS, 0 },
		{ "g_ShadowSkyClip", DX12_SCREENSPACE_T_SHADOW_SKY_CLIP, D3D_SRV_DIMENSION_TEXTURE2D, 0 },
		{ "g_ScreenSSRScene", DX12_SCREENSPACE_T_SSR_SCENE, D3D_SRV_DIMENSION_TEXTURE2D, D3D_SIF_TEXTURE_COMPONENTS },
		{ "g_ScreenSSRDepth", DX12_SCREENSPACE_T_SSR_DEPTH, D3D_SRV_DIMENSION_TEXTURE2D, 0 },
		{ "g_ScreenAO", DX12_SCREENSPACE_T_AO, D3D_SRV_DIMENSION_TEXTURE2D, 0 },
		{ "g_ScreenLocalContact0", DX12_SCREENSPACE_T_LOCAL_CONTACT + 0, D3D_SRV_DIMENSION_TEXTURE2D, 0 },
		{ "g_ScreenLocalContact1", DX12_SCREENSPACE_T_LOCAL_CONTACT + 1, D3D_SRV_DIMENSION_TEXTURE2D, 0 },
		{ "g_ScreenLocalContact2", DX12_SCREENSPACE_T_LOCAL_CONTACT + 2, D3D_SRV_DIMENSION_TEXTURE2D, 0 },
		{ "g_ScreenLocalContact3", DX12_SCREENSPACE_T_LOCAL_CONTACT + 3, D3D_SRV_DIMENSION_TEXTURE2D, 0 },
	};
	unsigned bit = 0;
	bool valid = false;
	for ( unsigned i = 0; i < ARRAYSIZE( blocks ); ++i )
	{
		const Block &block = blocks[i];
		if ( V_strcmp( binding.Name, block.name ) )
			continue;
		bit = 1u << i;
		auto *buffer = reflection->GetConstantBufferByName( binding.Name );
		D3D12_SHADER_BUFFER_DESC bd{};
		valid = binding.Type == D3D_SIT_CBUFFER && binding.BindPoint == block.reg && binding.BindCount == 1 &&
		        buffer && SUCCEEDED( buffer->GetDesc( &bd ) ) && bd.Type == D3D_CT_CBUFFER && bd.Size == block.size && bd.Variables == block.members;
		for ( UINT member = 0, offset = 0; valid && member < block.members; offset += block.memberSizes[member], ++member )
		{
			auto *variable = buffer->GetVariableByIndex( member );
			D3D12_SHADER_VARIABLE_DESC vd{};
			valid = variable && SUCCEEDED( variable->GetDesc( &vd ) ) && vd.Name && !V_strcmp( vd.Name, block.memberNames[member] ) &&
			        vd.StartOffset == offset && vd.Size == block.memberSizes[member];
		}
	}
	for ( unsigned i = 0; !bit && i < ARRAYSIZE( textures ); ++i )
	{
		const Texture &texture = textures[i];
		if ( V_strcmp( binding.Name, texture.name ) )
			continue;
		bit = 8u << i;
		valid = binding.Type == D3D_SIT_TEXTURE && binding.Dimension == texture.dimension && binding.ReturnType == D3D_RETURN_TYPE_FLOAT &&
		        binding.BindPoint == texture.reg && binding.BindCount == 1 && ( binding.uFlags & D3D_SIF_TEXTURE_COMPONENTS ) == texture.components;
	}
	if ( !valid || ( screenSeen & bit ) )
		return false;
	screenSeen |= bit;
	return true;
}

bool RequiresStaticPropReceiverShaderDX12( const char *logical )
{
	static const char *const models[] = {
		"vertexlit_and_unlit_generic_shadowmap_ps51", "vertexlit_and_unlit_generic_bump_shadowmap_ps51",
		"skin_shadowmap_ps51", "eyes_shadowmap_ps51", "eye_refract_shadowmap_ps51",
		"teeth_shadowmap_ps51", "teeth_bump_shadowmap_ps51", "treeleaf_shadowmap_ps51",
		"cable_shadowmap_ps51", "vortwarp_shadowmap_ps51"
	};
	for ( const char *model : models ) if ( logical && !V_strcmp(logical,model) ) return true;
	return false;
}
// Optimized shaders retain only the resources they use. The view block is the ABI marker;
// every retained binding must match, but unused textures/samplers may disappear.
bool ValidateLightingShaderDX12( const D3D12_SHADER_BYTECODE &bytecode, bool pixelStage, bool *lightingAbi, CUtlString &error, bool *sunVisibility, bool *propVisibility, bool *pbrSpots, bool *probeAbi )
{
	if ( lightingAbi )
		*lightingAbi = false;
	if ( sunVisibility ) *sunVisibility = false;
	if ( propVisibility ) *propVisibility = false;
	if ( pbrSpots ) *pbrSpots = false;
	if ( probeAbi ) *probeAbi = false;
	Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
	D3D12_SHADER_DESC desc{};
	if ( !bytecode.pShaderBytecode || !bytecode.BytecodeLength ||
	     FAILED( ReflectShaderDX12( bytecode.pShaderBytecode, bytecode.BytecodeLength, &reflection ) ) ||
	     FAILED( reflection->GetDesc( &desc ) ) )
	{
		error = "lighting shader reflection failed";
		return false;
	}
	if ( !ValidateHighresShaderResourcesDX12( reflection.Get(), desc, pixelStage, nullptr, error ) )
		return false;
	bool marker = false, space2 = false;
	unsigned seen = 0, pbrSeen = 0, probeSeen = 0, screenSeen = 0;
	const bool pixel = pixelStage && D3D12_SHVER_GET_TYPE( desc.Version ) == D3D12_SHVER_PIXEL_SHADER;
	const bool vertex = !pixelStage && D3D12_SHVER_GET_TYPE( desc.Version ) == D3D12_SHVER_VERTEX_SHADER;
	for ( UINT i = 0; i < desc.BoundResources; ++i )
	{
		D3D12_SHADER_INPUT_BIND_DESC binding{};
		if ( FAILED( reflection->GetResourceBindingDesc( i, &binding ) ) || !binding.Name )
		{
			error = "lighting resource binding reflection failed";
			return false;
		}
		if ( binding.Space == DX12_SCREENSPACE_REGISTER_SPACE )
		{
			// Backend-owned screen-space inputs (pixel stage): exact named camera, volume, sun-mask and scene bindings.
			// They never count as material data and never select a root signature by themselves.
			if ( !pixel || !ValidateScreenSpaceBinding( reflection.Get(), binding, screenSeen ) )
			{
				error = CUtlString( "screen-space (space 6) resource binding/layout mismatch: " ) + binding.Name;
				return false;
			}
			continue;
		}
		if ( binding.Space == DX12_PBR_REGISTER_SPACE || binding.Space == DX12_PROBE_REGISTER_SPACE )
		{
			// Backend-owned spaces, never material data. Space 5 is pixel-only; space 4 (ambient probes) may also be read by
			// a vertex shader, exists only beside the lighting view block and selects the lighting root signature; space 5
			// alone keeps the ordinary signature.
			const bool stageOk = pixel || ( vertex && binding.Space == DX12_PROBE_REGISTER_SPACE );
			if ( !stageOk || !( binding.Space == DX12_PBR_REGISTER_SPACE ? ValidatePbrSpotBinding( reflection.Get(), binding, pbrSeen ) :
			                                                               ValidateProbeBinding( reflection.Get(), binding, probeSeen ) ) )
			{
				error = CUtlString( "PBR/probe resource binding/layout mismatch: " ) + binding.Name;
				return false;
			}
			continue;
		}
		const dx12native::EngineCBufferLayoutDX12 *layout = nullptr;
		for ( const auto &candidate : dx12native::kLightingCBufferLayouts )
			if ( !V_strcmp( binding.Name, candidate.name ) )
				layout = &candidate;
		if ( binding.Space != DX12_LIGHTING_REGISTER_SPACE && !layout )
			continue;
		space2 = true;
		unsigned slot = 0;
		bool valid = ( pixel || vertex ) && binding.Space == DX12_LIGHTING_REGISTER_SPACE;
		if ( layout )
		{
			slot = layout->shaderRegister == DX12_LIGHTING_B_VIEW ? 0 : 14;
			auto *buffer = reflection->GetConstantBufferByName( binding.Name );
			D3D12_SHADER_BUFFER_DESC bd{};
			valid = valid && binding.Type == D3D_SIT_CBUFFER &&
			        binding.BindPoint == layout->shaderRegister && binding.BindCount == 1 &&
			        buffer && SUCCEEDED( buffer->GetDesc( &bd ) ) && bd.Type == D3D_CT_CBUFFER &&
			        bd.Name && !V_strcmp( bd.Name, layout->name ) &&
			        bd.Size == layout->byteSize && bd.Variables == layout->memberCount;
			if ( valid )
			{
				for ( UINT member = 0; member < layout->memberCount; ++member )
				{
					const auto &expected = layout->members[member];
					D3D12_SHADER_VARIABLE_DESC vd{};
					auto *variable = buffer->GetVariableByIndex( member );
					if ( !variable || FAILED( variable->GetDesc( &vd ) ) || !vd.Name ||
					     V_strcmp( vd.Name, expected.name ) || vd.StartOffset != expected.offset || vd.Size != expected.size )
					{
						valid = false;
						break;
					}
					if ( layout->shaderRegister == DX12_LIGHTING_B_PROP_DRAW )
					{
						D3D12_SHADER_TYPE_DESC type{};
						auto *shape = variable->GetType();
						if ( !shape || FAILED(shape->GetDesc(&type)) || type.Class != D3D_SVC_VECTOR ||
							type.Rows != 1 || type.Columns != 4 || type.Type != (member == 1 || member == 3 ? D3D_SVT_FLOAT : D3D_SVT_UINT) ||
							type.Elements != (member == 1 ? 3u : 0u) )
						{ valid = false; break; }
					}
				}
			}
			if ( layout->shaderRegister == DX12_LIGHTING_B_VIEW ) marker = true;
		}
		else if ( binding.Type == D3D_SIT_SAMPLER )
		{
			const bool comparison = ( binding.uFlags & D3D_SIF_COMPARISON_SAMPLER ) != 0;
			const bool shadow = comparison && binding.BindPoint == DX12_LIGHTING_S_COMPARISON && !V_strcmp( binding.Name, "g_ShadowCmpSampler" );
			valid = valid && binding.BindCount == 1 && shadow;
			slot = 15;
		}
		else
		{
			struct Resource
			{
				const char *name;
				UINT reg, count, stride;
			};
			static const Resource resources[] = {
				{ "g_ShadowLocalAtlas", DX12_LIGHTING_T_LOCAL_ATLAS_FIRST, DX12_SHADOW_MAX_LOCAL_PAGES, 0 },
				{ "g_ShadowCascadeAtlas", DX12_LIGHTING_T_CASCADE_ATLAS, 1, 0 },
				{ "g_ShadowStaticSun", DX12_LIGHTING_T_STATIC_SUN, 1, 0 },
				{ "g_ShadowLights", DX12_LIGHTING_T_LIGHTS, 1, sizeof( RuntimeShadowLightGpu ) },
				{ "g_ShadowTileRanges", DX12_LIGHTING_T_TILE_RANGES, 1, 8 },
				{ "g_ShadowTileIndices", DX12_LIGHTING_T_TILE_INDICES, 1, 4 },
				{ "g_ShadowSunVisibility", DX12_LIGHTING_T_SUN_VISIBILITY, 1, 0 },
				{ "g_ShadowVisibilityFaces", DX12_LIGHTING_T_VISIBILITY_FACES, 1, 16 },
				{ "g_ShadowVisibilityEntries", DX12_LIGHTING_T_VISIBILITY_ENTRIES, 1, 16 },
				{ "g_ShadowVisibilityPayload", DX12_LIGHTING_T_VISIBILITY_PAYLOAD, 1, 0 },
				{ "g_ShadowVisibilityPropMeshes", DX12_LIGHTING_T_PROP_MESHES, 1, 16 },
				{ "g_ShadowPropTriangles", DX12_LIGHTING_T_PROP_TRIANGLES, 1, sizeof(DX12StaticPropTriangleGpu) },
				{ "g_ShadowTileSpecular", DX12_LIGHTING_T_TILE_SPECULAR, 1, 16 },
			};
			const Resource *resource = nullptr;
			for ( unsigned r = 0; r < sizeof( resources ) / sizeof( *resources ); ++r )
			{
				if ( !V_strcmp( binding.Name, resources[r].name ) )
				{
					resource = &resources[r];
					slot = 1 + r;
					break;
				}
			}
			valid = valid && resource && binding.BindPoint == resource->reg && binding.BindCount == resource->count;
			if ( valid && resource->stride )
				valid = binding.Type == D3D_SIT_STRUCTURED && binding.Dimension == D3D_SRV_DIMENSION_BUFFER &&
				        binding.NumSamples == resource->stride && ValidateLightingStructuredType( reflection.Get(), binding );
			else if ( valid && resource->reg == DX12_LIGHTING_T_VISIBILITY_PAYLOAD )
				valid = binding.Type == D3D_SIT_BYTEADDRESS && binding.Dimension == D3D_SRV_DIMENSION_BUFFER;
			else if ( valid )
				valid = binding.Type == D3D_SIT_TEXTURE && binding.Dimension == D3D_SRV_DIMENSION_TEXTURE2D &&
				        binding.ReturnType == ( resource->reg == DX12_LIGHTING_T_SUN_VISIBILITY ? D3D_RETURN_TYPE_UINT : D3D_RETURN_TYPE_FLOAT ) &&
				        !( binding.uFlags & D3D_SIF_TEXTURE_COMPONENTS );
		}
		if ( !valid || ( seen & ( 1u << slot ) ) )
		{
			error = CUtlString( "lighting ABI 6 binding/layout mismatch: " ) + binding.Name;
			return false;
		}
		seen |= 1u << slot;
	}
	if ( space2 && !marker )
	{
		error = "space-2 resources require DX12LightingViewConstantsV1";
		return false;
	}
	// Probe textures and the sampler read the probe block's enable word; the block alone (a shader that never samples) is
	// legal. Space 4 selects the lighting root signature by itself: the baked pass of the two-pass PBR split
	// (LIGHTPASS 1) samples the probes but no longer references the view block.
	if ( probeSeen && !( probeSeen & 1 ) )
	{
		error = "space-4 resources require DX12ProbeConstantsV1";
		return false;
	}
	// World requires face/entries/payload; models require mesh/triangle/draw CB plus entries/payload.
	const unsigned propGroup = (1u<<11)|(1u<<12)|(1u<<14), lookup = (1u<<9)|(1u<<10);
	// The leaf VS reads the checked mesh vertex directly: it needs the prop constants and
	// visibility payload, not the triangle-to-vertex indirection required by the pixel ABI.
	const bool vertexProp = vertex && ( seen & propGroup ) == ( 1u << 14 ) && ( seen & lookup ) == lookup;
	if ( ((seen&(1u<<8)) && (seen&lookup)!=lookup) ||
		( ( seen & propGroup ) && ( ( seen & propGroup ) != propGroup || ( seen & lookup ) != lookup ) && !vertexProp ) )
	{
		error = "lighting ABI 6 incomplete visibility resource group";
		return false;
	}
	if ( seen & propGroup )
	{
		bool primitiveId = false;
		for ( UINT i = 0; i < desc.InputParameters; ++i )
		{
			D3D12_SIGNATURE_PARAMETER_DESC parameter{};
			if ( SUCCEEDED(reflection->GetInputParameterDesc(i,&parameter)) &&
				parameter.SystemValueType == ( vertexProp ? D3D_NAME_VERTEX_ID : D3D_NAME_PRIMITIVE_ID ) &&
				parameter.ComponentType == D3D_REGISTER_COMPONENT_UINT32 && parameter.Mask == 1 ) primitiveId = true;
		}
		if ( !primitiveId ) { error = "lighting ABI 6 prop lookup requires checked vertex or primitive ID"; return false; }
	}
	if ( propVisibility ) *propVisibility = vertexProp || (seen&propGroup)==propGroup;
	if ( sunVisibility ) *sunVisibility = ( seen & ( 1u << 7 ) ) != 0;
	if ( lightingAbi )
		*lightingAbi = marker || probeSeen != 0;
	if ( pbrSpots )
		*pbrSpots = pbrSeen != 0;
	if ( probeAbi )
		*probeAbi = probeSeen != 0;
	return true;
}
} // namespace shaderapidx12
