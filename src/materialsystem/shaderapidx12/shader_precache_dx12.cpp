//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Development-only `shader_precache` command. The console callback only parses and queues a
//          copy of its arguments; the recording owner drains the queue in BeginFrame, opens the VCS
//          files read-only, decodes every present static/dynamic combo, reflects each payload and
//          reports native/legacy counts and failures. It never writes, replaces or compiles shaders,
//          and PSO warming is not implied: pipeline state depends on per-draw snapshot/raster/format state.
//
//=============================================================================//
#include "shaderapi_dx12.h"
#include "shader_reflect_dx12.h"
#include "shaderdevice_dx12.h"
#include "shader_vcs_dx12.h"
#include "vertex_layout_dx12.h"
#include "native_engine_cbuffers_dx12.h"
#include "filesystem.h"
#include "tier1/convar.h"
#include "tier1/strtools.h"
#include "tier1/utlstring.h"
#include "tier1/utlvector.h"

#include <d3dcompiler.h>
#include <d3d12shader.h>
#include <wrl/client.h>

namespace shaderapidx12
{

struct PrecacheCounts
{
	unsigned m_nFiles = 0;
	unsigned m_nStatics = 0;
	unsigned m_nCombos = 0;
	unsigned m_nSkipped = 0;
	unsigned m_nNative = 0;
	unsigned m_nLegacy = 0;
	unsigned m_nFailures = 0;

	void Add( const PrecacheCounts &other )
	{
		m_nFiles += other.m_nFiles;
		m_nStatics += other.m_nStatics;
		m_nCombos += other.m_nCombos;
		m_nSkipped += other.m_nSkipped;
		m_nNative += other.m_nNative;
		m_nLegacy += other.m_nLegacy;
		m_nFailures += other.m_nFailures;
	}
};

static bool IsDxbc( const VcsPayload &payload )
{
	return payload.tokens.Count() >= 4 && !memcmp( payload.tokens.Base(), "DXBC", 4 );
}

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

static bool ValidateDepthRestoreConstants( ID3D12ShaderReflection *reflection, const D3D12_SHADER_INPUT_BIND_DESC &binding,
                                          const char *logical, VcsStage stage )
{
	const bool restore = ( stage == VcsStage::Vertex && !V_strcmp( logical, "shadow_depth_restore_vs51" ) ) ||
	                     ( stage == VcsStage::Pixel && !V_strcmp( logical, "shadow_depth_restore_ps51" ) );
	if ( !restore || binding.Type != D3D_SIT_CBUFFER || binding.Space != 0 || binding.BindPoint != 0 ||
	     binding.BindCount != 1 || V_strcmp( binding.Name, "ShadowDepthRestoreConstants" ) )
		return false;
	auto *buffer = reflection->GetConstantBufferByName( binding.Name );
	D3D12_SHADER_BUFFER_DESC bd{};
	if ( !buffer || FAILED( buffer->GetDesc( &bd ) ) || bd.Type != D3D_CT_CBUFFER || bd.Size != 64 || bd.Variables != 4 )
		return false;
	static const char *const names[] = { "srcRect", "dstRect", "srcSize", "dstSize" };
	for ( UINT i = 0; i < 4; ++i )
	{
		auto *variable = buffer->GetVariableByIndex( i );
		D3D12_SHADER_VARIABLE_DESC vd{};
		D3D12_SHADER_TYPE_DESC td{};
		if ( !variable || FAILED( variable->GetDesc( &vd ) ) || !vd.Name || V_strcmp( vd.Name, names[i] ) ||
		     vd.StartOffset != i * 16 || vd.Size != 16 || FAILED( variable->GetType()->GetDesc( &td ) ) ||
		     td.Class != D3D_SVC_VECTOR || td.Type != D3D_SVT_UINT || td.Rows != 1 || td.Columns != 4 || td.Elements )
			return false;
	}
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Reflects a native payload's space-1 cbuffers against the backend engine layouts; material
//          blocks are reported by name/register/size (their layout hash is checked at draw time against
//          the bridge write).
//-----------------------------------------------------------------------------
static bool ReflectNative( const VcsPayload &payload, VcsStage stage, const char *logical, CUtlString &error )
{
	Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
	if ( FAILED( ReflectShaderDX12( payload.tokens.Base(), payload.tokens.Count(), &reflection ) ) )
	{
		error = "shader reflection failed";
		return false;
	}
	D3D12_SHADER_DESC desc{};
	if ( FAILED( reflection->GetDesc( &desc ) ) )
	{
		error = "reflection description failed";
		return false;
	}
	const UINT nType = D3D12_SHVER_GET_TYPE( desc.Version );
	if ( nType != static_cast<UINT>( stage ) )
	{
		error = "DXBC stage does not match the VCS stage";
		return false;
	}
	if ( ExtraGraphicsVcsStageDX12( stage ) )
	{
		ExtraStageReflectionDX12 extra;
		if ( ReflectExtraStageDX12( *reflection.Get(), desc, extra ) )
			return true;
		error = "invalid extra graphics stage (only b0 space0 VS floats)";
		return false;
	}
	CUtlVector<ShaderInputElementDX12> inputs;
	if ( stage == VcsStage::Vertex && !ReadShaderInputSignatureDX12( payload.tokens.Base(), payload.tokens.Count(), inputs ) )
	{
		error = "input signature reflection failed";
		return false;
	}
	D3D12_SHADER_BYTECODE bytecode{ payload.tokens.Base(), static_cast<SIZE_T>( payload.tokens.Count() ) };
	if ( !ValidateLightingShaderDX12( bytecode, stage == VcsStage::Pixel, nullptr, error ) )
		return false;
	for ( UINT i = 0; i < desc.BoundResources; ++i )
	{
		D3D12_SHADER_INPUT_BIND_DESC binding{};
		if ( FAILED( reflection->GetResourceBindingDesc( i, &binding ) ) )
		{
			error = "resource binding reflection failed";
			return false;
		}
		if ( stage == VcsStage::Compute )
		{
			if ( binding.Type == D3D_SIT_CBUFFER && binding.Space != 1 )
			{
				error = "compute cbuffer is outside space 1";
				return false;
			}
			if ( binding.Type != D3D_SIT_CBUFFER )
			{
				if ( binding.Space != 0 )
				{
					error = "compute SRV/UAV/sampler is outside space 0";
					return false;
				}
				const bool bSrv = binding.Type == D3D_SIT_TEXTURE || binding.Type == D3D_SIT_TBUFFER || binding.Type == D3D_SIT_STRUCTURED || binding.Type == D3D_SIT_BYTEADDRESS;
				const UINT nMaxSlots = binding.Type == D3D_SIT_SAMPLER ? 2u :
				    bSrv                                               ? ComputeBindings::kMaxSRVs :
				                                                         ComputeBindings::kMaxUAVs;
				if ( binding.BindPoint >= nMaxSlots || !binding.BindCount || binding.BindCount > nMaxSlots - binding.BindPoint )
				{
					error = "compute resource exceeds root-signature slot range";
					return false;
				}
			}
		}
		if ( binding.Type == D3D_SIT_CBUFFER && binding.Space == 0 &&
		     !ValidateDepthRestoreConstants( reflection.Get(), binding, logical, stage ) )
		{
			error = CUtlString( "space-0 cbuffer outside depth-restore contract: " ) + binding.Name;
			return false;
		}
		if ( binding.Type != D3D_SIT_CBUFFER || binding.Space != 1 )
			continue;
		if ( stage == VcsStage::Compute && ( binding.BindPoint != 0 || binding.BindCount != 1 ) )
		{
			error = "compute cbuffer is not a single b0 space 1 binding";
			return false;
		}
		ID3D12ShaderReflectionConstantBuffer *pBuffer = reflection->GetConstantBufferByName( binding.Name );
		D3D12_SHADER_BUFFER_DESC bufferDesc{};
		if ( !pBuffer || FAILED( pBuffer->GetDesc( &bufferDesc ) ) )
		{
			error = CUtlString( "cbuffer reflection failed: " ) + binding.Name;
			return false;
		}
		for ( const dx12native::EngineCBufferLayoutDX12 &engine : dx12native::kEngineCBufferLayouts )
		{
			if ( !V_strcmp( engine.name, binding.Name ) && ( engine.shaderRegister != binding.BindPoint || engine.byteSize != bufferDesc.Size ) )
			{
				error = CUtlString( "engine cbuffer layout mismatch: " ) + binding.Name;
				return false;
			}
		}
		const unsigned nFirst = stage == VcsStage::Vertex ? 2u : stage == VcsStage::Pixel ? 1u : 0u;
		bool bEngine = false;
		for ( const dx12native::EngineCBufferLayoutDX12 &layout : dx12native::kEngineCBufferLayouts )
			bEngine |= !V_strcmp( layout.name, binding.Name );
		const unsigned nMaxBytes = stage == VcsStage::Compute ? 256u : 65536u;
		if ( !bEngine && ( binding.BindPoint < nFirst || binding.BindPoint > 7 || ( bufferDesc.Size & 15 ) || bufferDesc.Size > nMaxBytes ) )
		{
			error = CUtlString( "material cbuffer outside the space-1 slot contract: " ) + binding.Name;
			return false;
		}
	}
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Opens one VCS file and decodes/reflects every present combo, or only
//          nOnlyStatic/nOnlyDynamic when they are non-negative.
//-----------------------------------------------------------------------------
static PrecacheCounts ValidateFile( IFileSystem &filesystem, const char *pszName, VcsStage stage, int nOnlyStatic, int nOnlyDynamic )
{
	PrecacheCounts counts;
	ShaderVcsFile file;
	CUtlString error;
	if ( !file.Open( filesystem, pszName, stage, error ) )
	{
		++counts.m_nFailures;
		Warning( "shader_precache: %s\n", error.Get() );
		return counts;
	}
	++counts.m_nFiles;
	const char *pszStage = kVcsStageNames[static_cast<int>( stage )];
	uint32_t nStaticIndex = 0;
	bool bFoundStatic = nOnlyStatic < 0;
	for ( size_t nOrdinal = 0; file.StaticComboIndex( nOrdinal, nStaticIndex ); ++nOrdinal )
	{
		if ( nOnlyStatic >= 0 && nStaticIndex != static_cast<uint32_t>( nOnlyStatic ) )
			continue;
		bFoundStatic = true;
		if ( !file.LoadStaticCombo( nStaticIndex, error ) )
		{
			++counts.m_nFailures;
			Warning( "shader_precache: %s\n", error.Get() );
			continue;
		}
		++counts.m_nStatics;
		for ( uint32_t nDynamic = 0; nDynamic < file.DynamicComboCount(); ++nDynamic )
		{
			if ( nOnlyDynamic >= 0 && nDynamic != static_cast<uint32_t>( nOnlyDynamic ) )
				continue;
			const VcsPayload *pPayload = file.DynamicPayload( nStaticIndex, nDynamic );
			if ( !pPayload )
			{
				++counts.m_nSkipped;
				if ( nOnlyDynamic >= 0 )
					Msg( "shader_precache: %s %s static %u dynamic %u is a skipped combo (not combo 0)\n", pszStage, pszName, nStaticIndex, nDynamic );
				continue;
			}
			++counts.m_nCombos;
			if ( !IsDxbc( *pPayload ) )
			{
				++counts.m_nLegacy;
				continue;
			}
			++counts.m_nNative;
			if ( !ReflectNative( *pPayload, stage, pszName, error ) )
			{
				++counts.m_nFailures;
				Warning( "shader_precache: %s %s static %u dynamic %u: %s\n", pszStage, pszName, nStaticIndex, nDynamic, error.Get() );
			}
		}
	}
	if ( !bFoundStatic )
	{
		++counts.m_nFailures;
		Warning( "shader_precache: %s %s has no static combo %d\n", pszStage, pszName, nOnlyStatic );
	}
	Msg( "shader_precache: %s %s (%s) statics=%u combos=%u skipped=%u native=%u legacy=%u failures=%u\n", pszStage, pszName,
	    file.Path(), counts.m_nStatics, counts.m_nCombos, counts.m_nSkipped, counts.m_nNative, counts.m_nLegacy, counts.m_nFailures );
	return counts;
}

//-----------------------------------------------------------------------------
// Purpose: Enumerates logicals in a published native shader-stage directory.
//-----------------------------------------------------------------------------
static void ForEachPublished( IFileSystem &filesystem, const char *pszPattern, VcsStage stage, PrecacheCounts &total )
{
	FileFindHandle_t hFind = FILESYSTEM_INVALID_FIND_HANDLE;
	for ( const char *pszFile = filesystem.FindFirstEx( pszPattern, "GAME", &hFind ); pszFile; pszFile = filesystem.FindNext( hFind ) )
	{
		if ( pszFile[0] == '.' || filesystem.FindIsDirectory( hFind ) )
			continue;
		CUtlString name( pszFile );
		// Cut at the last ".vcs".
		char *pszDot = nullptr;
		for ( char *pszHit = V_strstr( name.GetForModify(), ".vcs" ); pszHit; pszHit = V_strstr( pszHit + 1, ".vcs" ) )
			pszDot = pszHit;
		if ( !pszDot )
			continue;
		*pszDot = '\0';
		total.Add( ValidateFile( filesystem, name.Get(), stage, -1, -1 ) );
	}
	if ( hFind != FILESYSTEM_INVALID_FIND_HANDLE )
		filesystem.FindClose( hFind );
}

//-----------------------------------------------------------------------------
// Purpose: Queues a request from the console thread; drained by ProcessShaderPrecacheRequests.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::QueueShaderPrecacheRequest( const char *pszName, int nStaticIndex, int nDynamicIndex )
{
	AUTO_LOCK( m_PrecacheMutex );
	if ( !m_bPrecacheAccepting )
	{
		Warning( "shader_precache: rejected, the renderer is shut down\n" );
		return;
	}
	m_PrecacheRequests.AddToTail( { CUtlString( pszName ), nStaticIndex, nDynamicIndex } );
}

//-----------------------------------------------------------------------------
// Purpose: Runs the queued requests on the recording owner and reports totals.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ProcessShaderPrecacheRequests()
{
	CUtlVector<PrecacheRequestDX12> requests;
	{
		AUTO_LOCK( m_PrecacheMutex );
		if ( !m_PrecacheRequests.Count() )
			return;
		requests.Swap( m_PrecacheRequests );
	}
	IFileSystem *pFileSystem = g_pShaderDeviceMgrDX12 ? g_pShaderDeviceMgrDX12->HostFileSystem() : nullptr;
	if ( !pFileSystem || !m_pDevice || !m_pDevice->IsRecordingOwner() )
	{
		Warning( "shader_precache: dropped %d request(s): no filesystem or not on the recording owner\n", requests.Count() );
		return;
	}
	for ( int i = 0; i < requests.Count(); ++i )
	{
		const PrecacheRequestDX12 &request = requests[i];
		PrecacheCounts total;
		if ( !V_stricmp( request.name.String(), "all" ) )
		{
			for ( int stage = 0; stage < ARRAYSIZE( kVcsStageDirectories ); ++stage )
			{
				char pattern[32];
				V_snprintf( pattern, sizeof( pattern ), "shaders/%s/*.vcs", kVcsStageDirectories[stage] );
				ForEachPublished( *pFileSystem, pattern, static_cast<VcsStage>( stage ), total );
			}
		}
		else
		{
			// Native-only logicals identify their stage by suffix. Ambiguous legacy names still try both VS and PS.
			const char *pszName = request.name.String();
			const bool bVertex = V_strstr( pszName, "_vs" ) != nullptr;
			const bool bPixel = V_strstr( pszName, "_ps" ) != nullptr;
			const char *suffix = V_strrchr( pszName, '_' );
			VcsStage stage = VcsStage::Pixel;
			for ( int index = static_cast<int>( VcsStage::Geometry ); index < ARRAYSIZE( kVcsStageNames ); ++index )
				if ( suffix && !V_strncmp( suffix + 1, kVcsStageNames[index], 2 ) )
					stage = static_cast<VcsStage>( index );
			if ( !LegacyVcsStageDX12( stage ) )
			{
				total.Add( ValidateFile( *pFileSystem, pszName, stage, request.staticIndex, request.dynamicIndex ) );
			}
			else
			{
				if ( bVertex || !bPixel )
					total.Add( ValidateFile( *pFileSystem, pszName, VcsStage::Vertex, request.staticIndex, request.dynamicIndex ) );
				if ( bPixel || !bVertex )
					total.Add( ValidateFile( *pFileSystem, pszName, VcsStage::Pixel, request.staticIndex, request.dynamicIndex ) );
			}
		}
		Msg( "shader_precache %s: files=%u statics=%u combos=%u skipped=%u native=%u legacy=%u failures=%u (validation only; PSOs are created per draw state)\n",
		    request.name.String(), total.m_nFiles, total.m_nStatics, total.m_nCombos, total.m_nSkipped, total.m_nNative, total.m_nLegacy, total.m_nFailures );
	}
}

//-----------------------------------------------------------------------------
// Purpose: Opens/closes the request queue; closing drops pending requests.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetShaderPrecacheAccepting( bool bAccepting )
{
	AUTO_LOCK( m_PrecacheMutex );
	m_bPrecacheAccepting = bAccepting;
	if ( !bAccepting )
		m_PrecacheRequests.Purge();
}

} // namespace shaderapidx12

//-----------------------------------------------------------------------------
// Purpose: shader_precache <logicalName> [staticIndex] [dynamicIndex] | shader_precache all
//-----------------------------------------------------------------------------
static void ShaderPrecacheCommand( const CCommand &args )
{
	if ( args.ArgC() < 2 )
	{
		Msg( "usage: shader_precache <logicalName> [staticIndex] [dynamicIndex] | shader_precache all\n" );
		return;
	}
	if ( !shaderapidx12::g_pShaderAPIDX12 )
	{
		Warning( "shader_precache: rejected, the DX12 renderer is not active\n" );
		return;
	}
	const int nStaticIndex = args.ArgC() > 2 ? V_atoi( args[2] ) : -1;
	const int nDynamicIndex = args.ArgC() > 3 ? V_atoi( args[3] ) : -1;
	if ( ( args.ArgC() > 2 && nStaticIndex < 0 ) || ( args.ArgC() > 3 && nDynamicIndex < 0 ) )
	{
		Warning( "shader_precache: indices must be non-negative (static is the already-multiplied Source index)\n" );
		return;
	}
	shaderapidx12::g_pShaderAPIDX12->QueueShaderPrecacheRequest( args[1], nStaticIndex, nDynamicIndex );
	Msg( "shader_precache: queued %s; results are reported by the render thread at the next frame\n", args[1] );
}

// Development command: FCVAR_CHEAT (requires sv_cheats 1). Not FCVAR_DEVELOPMENTONLY, which retail engines refuse
// to dispatch at all ("Unknown command").
static ConCommand shader_precache( "shader_precache", ShaderPrecacheCommand,
    "Development only: validate/reflect published VCS payloads (logical name [static] [dynamic], or 'all') on the render thread", FCVAR_CHEAT );
