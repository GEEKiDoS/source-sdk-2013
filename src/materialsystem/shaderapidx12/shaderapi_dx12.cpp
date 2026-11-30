//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: DX12 shader API; source matrix, lighting and standard-constant CPU behavior adapted from Valve's shader API.
//
//=============================================================================//

#include "shaderapi_dx12.h"
#include "render_alloc_stats_dx12.h"
#include "hitch_stats_dx12.h"
#include "shader_reflect_dx12.h"
#include "shadershadow_dx12.h"
#include "hardwareconfig_dx12.h"
#include "lighting_dx12.h"
#include "highres_lightmaps_dx12.h"
#include "shadowmap_bsp.h"
#include "tracy_dx12.h"
#include "materialsystem/stdshaders/common_hlsl_cpp_consts.h"
#include "materialsystem/mod_impl/mod_dx12_host.h"
#include "model_coverage_strides.h"
#include "texture_group_names.h"

#include "shaderapi/ishaderutil.h"
#include "shaderapi/commandbuffer.h"
#include "materialsystem/materialsystem_config.h"
#include "materialsystem/ishadersystem_declarations.h"
#include "renderparm.h"
#include "tier1/keyvalues.h"
#include "tier1/convar.h"
#include "tier1/utlsymbol.h"
#include "tier1/utlstring.h"
#include "tier1/strtools.h"
#include "tier0/platform.h"
#include "tier0/dbg.h"
#include "tier0/icommandline.h"
#include <cstdarg>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <climits>
#include <algorithm>
#include <cmath>
#include <thread>
#include <intrin.h>
#include <emmintrin.h>
#include <d3dcompiler.h>
#include <d3d12shader.h>

using namespace shaderapidx12;

CON_COMMAND( dx12_firstuse_stats, "Cumulative renderer first-use counts and CPU decode time" )
{
	Msg( "DX12 firstuse: decodes %llu decodeUs %llu textures %llu uploads %llu creates %llu libraryHits %llu\n",
		g_FirstUse.decodes.load(), g_FirstUse.decodeUs.load(), g_FirstUse.textures.load(),
		g_FirstUse.uploads.load(), g_FirstUse.creates.load(), g_FirstUse.libraryHits.load() );
}

// Only constructed on a CPU shader cache miss. Match the PSO trace's
// PresentMon timebase, including failures and early returns.
struct ShaderFirstUseTrace
{
	const char *name;
	LARGE_INTEGER start{};
	explicit ShaderFirstUseTrace( const char *label ) : name( label )
	{
		static const bool enabled = CommandLine()->CheckParm( "-dx12psotrace" ) != nullptr;
		if ( enabled ) QueryPerformanceCounter( &start );
	}
	~ShaderFirstUseTrace()
	{
		if ( !start.QuadPart ) return;
		LARGE_INTEGER end, hz;
		QueryPerformanceCounter( &end );
		QueryPerformanceFrequency( &hz );
		Msg( "DX12 shader firstuse %s qpc_ms %.4f duration_ms %.4f\n", name,
			start.QuadPart * 1000.0 / hz.QuadPart, ( end.QuadPart - start.QuadPart ) * 1000.0 / hz.QuadPart );
	}
};

//-----------------------------------------------------------------------------
// Purpose: FNV-1a key of a vertex layout's semantics, formats and offsets
//-----------------------------------------------------------------------------
static uint64_t TranslationLayoutKey( const VertexLayoutDX12 &layout )
{
	uint64_t key = 1469598103934665603ull;
	const auto mix = [&]( uint64_t value )
	{
		key ^= value;
		key *= 1099511628211ull;
	};
	mix( layout.stride );
	mix( layout.inputCount );
	for ( uint32_t i = 0; i < layout.inputCount; ++i )
	{
		for ( const char *name = layout.inputs[i].semantic; *name; ++name )
			mix( static_cast<unsigned char>( *name ) );
		mix( layout.inputs[i].semanticIndex );
		mix( layout.inputs[i].format );
		mix( layout.inputs[i].inputSlot );
		mix( layout.inputs[i].byteOffset );
		mix( layout.inputs[i].integerToFloat );
	}
	return key;
}

//-----------------------------------------------------------------------------
// Purpose: Appends the canonical text of one reflected cbuffer member type (recursing into
//          struct members) to the string hashed by ReflectNativeCBuffersDX12
//-----------------------------------------------------------------------------
static void HashReflectedTypeDX12( ID3D12ShaderReflectionType *pType, const D3D12_SHADER_TYPE_DESC &desc, CUtlString &canonical )
{
	char szField[96];
	V_snprintf( szField, sizeof( szField ), "%d,%d,%u,%u,%u", static_cast<int>( desc.Class ), static_cast<int>( desc.Type ), desc.Rows, desc.Columns, desc.Elements );
	canonical += szField;
	if ( desc.Class != D3D_SVC_STRUCT )
		return;
	canonical += "{";
	for ( UINT i = 0; i < desc.Members; ++i )
	{
		ID3D12ShaderReflectionType *pMember = pType->GetMemberTypeByIndex( i );
		D3D12_SHADER_TYPE_DESC memberDesc{};
		if ( !pMember || FAILED( pMember->GetDesc( &memberDesc ) ) )
			continue;
		canonical += pType->GetMemberTypeName( i );
		canonical += ":";
		HashReflectedTypeDX12( pMember, memberDesc, canonical );
		UINT nEnd = 0;
		if ( i + 1 < desc.Members )
		{
			D3D12_SHADER_TYPE_DESC next{};
			if ( SUCCEEDED( pType->GetMemberTypeByIndex( i + 1 )->GetDesc( &next ) ) )
				nEnd = next.Offset;
		}
		else
			nEnd = desc.Elements ? memberDesc.Offset + desc.Elements : memberDesc.Offset;
		V_snprintf( szField, sizeof( szField ), ":%u:%u;", memberDesc.Offset, nEnd >= memberDesc.Offset ? nEnd - memberDesc.Offset : 0 );
		canonical += szField;
	}
	canonical += "}";
}

// Native sampler roles are publication metadata; reflection verifies the separate
// resource ABI rather than inferring a role from sampler/register coincidence.
static bool ValidateHighresShaderDX12( ID3D12ShaderReflection *reflection, const D3D12_SHADER_DESC &shader, bool pixelStage, bool &highresAbi )
{
	highresAbi = false;
	unsigned seen = 0;
	const char *names[] = { "HlightOwnerIds", "HlightFaces", "HlightTiles", "HlightDynamic",
		"HlightPages2048", "HlightPages4096", "HlightPages8192", "HlightPages16384",
		"HlightSun0", "HlightSun1", "HlightSun2", "HlightSun3" };
	for ( UINT i = 0; i < shader.BoundResources; ++i )
	{
		D3D12_SHADER_INPUT_BIND_DESC b{};
		if ( FAILED( reflection->GetResourceBindingDesc( i, &b ) ) ) return false;
		if ( b.Space != 3 ) continue;
		if ( !pixelStage || D3D12_SHVER_GET_TYPE( shader.Version ) != D3D12_SHVER_PIXEL_SHADER || b.BindCount != 1 || !b.Name ) return false;
		if ( b.Type == D3D_SIT_CBUFFER )
		{
			if ( b.BindPoint || V_strcmp( b.Name, "DX12HighresDrawConstants" ) ) return false;
			auto *buffer = reflection->GetConstantBufferByName( b.Name );
			D3D12_SHADER_BUFFER_DESC desc{};
			if ( !buffer || FAILED( buffer->GetDesc( &desc ) ) || desc.Size != 320 || desc.Variables != 3 ) return false;
			const char *members[3] = { "cHlightRoute", "cHlightModelToWorld", "cHlightStyles" };
			const UINT offsets[3] = { 0, 16, 64 }, sizes[3] = { 16, 48, 256 }, elements[3] = { 0, 3, 16 };
			for ( UINT j = 0; j < 3; ++j )
			{
				auto *variable = buffer->GetVariableByIndex( j );
				D3D12_SHADER_VARIABLE_DESC v{};
				D3D12_SHADER_TYPE_DESC t{};
				if ( !variable || FAILED( variable->GetDesc( &v ) ) || !variable->GetType() ||
					FAILED( variable->GetType()->GetDesc( &t ) ) || V_strcmp( v.Name, members[j] ) ||
					v.StartOffset != offsets[j] || v.Size != sizes[j] || t.Class != D3D_SVC_VECTOR ||
					t.Type != ( j ? D3D_SVT_FLOAT : D3D_SVT_UINT ) || t.Rows != 1 || t.Columns != 4 || t.Elements != elements[j] )
					return false;
			}
			seen |= 1u << 12;
		}
		else if ( b.Type == D3D_SIT_SAMPLER )
		{
			if ( b.BindPoint || V_strcmp( b.Name, "HlightLinear" ) || ( b.uFlags & D3D_SIF_COMPARISON_SAMPLER ) ) return false;
			seen |= 1u << 13;
		}
		else if ( b.Type == D3D_SIT_UAV_RWBYTEADDRESS )
		{
			if ( b.BindPoint || V_strcmp( b.Name, "HlightFailure" ) || b.Dimension != D3D_SRV_DIMENSION_BUFFER ) return false;
			seen |= 1u << 14;
		}
		else
		{
			if ( b.BindPoint >= ARRAYSIZE( names ) || V_strcmp( b.Name, names[b.BindPoint] ) ) return false;
			const UINT slot = b.BindPoint;
			const bool structured = slot == 1 || slot == 2;
			if ( b.Type != ( structured ? D3D_SIT_STRUCTURED : D3D_SIT_TEXTURE ) ||
				b.Dimension != ( structured ? D3D_SRV_DIMENSION_BUFFER : slot < 4 ? D3D_SRV_DIMENSION_TEXTURE2D : D3D_SRV_DIMENSION_TEXTURE2DARRAY ) ||
				( !structured && b.ReturnType != ( slot == 0 ? D3D_RETURN_TYPE_UINT : D3D_RETURN_TYPE_FLOAT ) ) ) return false;
			if ( structured )
			{
				auto *buffer = reflection->GetConstantBufferByName( b.Name );
				D3D12_SHADER_BUFFER_DESC bd{};
				if ( b.NumSamples != ( slot == 1 ? 132u : 12u ) || !buffer ||
					FAILED( buffer->GetDesc( &bd ) ) || bd.Type != D3D_CT_RESOURCE_BIND_INFO || bd.Variables != 1 ) return false;
				auto *variable = buffer->GetVariableByIndex( 0 );
				auto *type = variable ? variable->GetType() : nullptr;
				D3D12_SHADER_TYPE_DESC td{};
				if ( !type || FAILED( type->GetDesc( &td ) ) ) return false;
				if ( slot == 2 )
				{
					if ( td.Class != D3D_SVC_VECTOR || td.Type != D3D_SVT_UINT || td.Rows != 1 || td.Columns != 3 || td.Elements ) return false;
				}
				else
				{
					const char *faceMembers[4] = { "owner", "styles", "tiles", "bakedModelToWorld" };
					if ( td.Class != D3D_SVC_STRUCT || td.Elements || td.Members != 4 ) return false;
					for ( UINT member = 0; member < 4; ++member )
					{
						auto *mt = type->GetMemberTypeByIndex( member );
						D3D12_SHADER_TYPE_DESC md{};
						const char *name = type->GetMemberTypeName( member );
						const UINT offset = member == 0 ? 0u : member == 1 ? 16u : member == 2 ? 20u : 84u;
						const UINT elements = member == 2 ? 4u : member == 3 ? 3u : 0u;
						const bool vector = member != 1;
						if ( !name || V_strcmp( name, faceMembers[member] ) || !mt ||
							FAILED( mt->GetDesc( &md ) ) || md.Offset != offset ||
							md.Class != ( vector ? D3D_SVC_VECTOR : D3D_SVC_SCALAR ) ||
							md.Type != ( member == 3 ? D3D_SVT_FLOAT : D3D_SVT_UINT ) ||
							md.Rows != 1 || md.Columns != ( vector ? 4u : 1u ) || md.Elements != elements ) return false;
					}
				}
			}
			seen |= 1u << slot;
		}
	}
	highresAbi = seen != 0;
	// RGB-only variants can drop the four sun views; sun-only variants can drop t3.
	// The required owner-ID binding name distinguishes this ABI from stale eight-SRV packs.
	const unsigned mask = seen | ( 1u << 3 );
	return !seen || mask == 0x7fffu || mask == 0x70ffu;
}

bool shaderapidx12::ValidateHighresShaderResourcesDX12( ID3D12ShaderReflection *reflection, const D3D12_SHADER_DESC &shader, bool pixelStage, bool *highresAbi, CUtlString &error )
{
	bool present = false;
	if ( !reflection || !ValidateHighresShaderDX12( reflection, shader, pixelStage, present ) )
	{
		error = "highres space-3 shader resource/layout mismatch";
		return false;
	}
	if ( highresAbi ) *highresAbi = present;
	return true;
}
//-----------------------------------------------------------------------------
// Purpose: Reflects every register-space-1 cbuffer of a native record once: name, binding, size, member
//          table and the canonical FNV-1a layout hash shared with the packer and generated C++ blocks.
//-----------------------------------------------------------------------------
bool shaderapidx12::ReflectNativeCBuffersDX12( ShaderRecordDX12 *record )
{
	if ( !record->legacyBytecode.IsEmpty() || record->nativeReflectionReady )
		return true;
	ShaderFirstUseTrace trace( "reflection" );
	Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
	const D3D12_SHADER_BYTECODE bytecode = record->Bytecode();
	if ( !bytecode.pShaderBytecode || FAILED( ReflectShaderDX12( bytecode.pShaderBytecode, bytecode.BytecodeLength, &reflection ) ) )
		return false;
	D3D12_SHADER_DESC shader{};
	if ( FAILED( reflection->GetDesc( &shader ) ) )
		return false;
	CUtlString lightingError;
	if ( !ValidateLightingShaderDX12( bytecode, record->stagePixel, &record->lightingAbi, lightingError, &record->sunVisibilityAbi, &record->propVisibilityAbi, &record->pbrSpots, &record->probeAbi ) )
	{
		Warning( "%s: %s\n", SHADOWMAP_ERR_SHADER_UNAVAILABLE, lightingError.Get() );
		return false;
	}
	bool highresResources = false;
	if ( !ValidateHighresShaderDX12( reflection.Get(), shader, record->stagePixel, highresResources ) ||
		( highresResources && ( !record->highresAbi || !record->samplerRolesReady ) ) )
		return false;
	if ( record->highresAbi && record->stagePixel && !highresResources )
		record->lightmapSamplerMask = 0; // Published alpha-only/replay combo, no RGB participation.
	record->nativeCBuffers.RemoveAll();
	record->nativeAbiHash = dx12native::kFnvOffset;
	record->nativeSamplerMask = 0;
	record->nativeCBufferMask = 0;
	for ( UINT i = 0; i < shader.BoundResources; ++i )
	{
		D3D12_SHADER_INPUT_BIND_DESC binding{};
		if ( FAILED( reflection->GetResourceBindingDesc( i, &binding ) ) )
			return false;
		if ( binding.Space == 0 && binding.Type == D3D_SIT_TEXTURE && binding.BindPoint < 16 && binding.BindCount <= 16 - binding.BindPoint )
			record->nativeSamplerMask |= ( ( 1u << binding.BindCount ) - 1u ) << binding.BindPoint;
		// Spaces 3 (highres), 4 (ambient probes), 5 (PBR projected lights) and 6 (screen-space view/volumetric blocks) are
		// owned draw ABIs, not material constant blocks; ValidateLightingShaderDX12 above admitted only their named layouts.
		if ( binding.Type != D3D_SIT_CBUFFER || binding.Space == 3 || binding.Space == DX12_PROBE_REGISTER_SPACE || binding.Space == DX12_PBR_REGISTER_SPACE || binding.Space == DX12_SCREENSPACE_REGISTER_SPACE )
			continue;
		ShaderRecordDX12::NativeCBufferBindingDX12 reflected;
		reflected.name = binding.Name;
		if ( reflected.name == ( record->stagePixel ? "DX12GameRegistersPS" : "DX12GameRegistersVS" ) )
			record->gameRegisters = true;
		reflected.shaderRegister = binding.BindPoint;
		if ( binding.Space == 1 && binding.BindPoint < 8 )
		{
			// Include all array elements, not just the first register. A zero
			// count denotes an unbounded range through the end of the table.
			const UINT remaining = 8 - binding.BindPoint;
			const UINT count = binding.BindCount ? MIN( binding.BindCount, remaining ) : remaining;
			record->nativeCBufferMask |= ( ( 1u << count ) - 1u ) << binding.BindPoint;
		}
		reflected.registerSpace = binding.Space;
		ID3D12ShaderReflectionConstantBuffer *pBuffer = reflection->GetConstantBufferByName( binding.Name );
		D3D12_SHADER_BUFFER_DESC bufferDesc{};
		if ( !pBuffer || FAILED( pBuffer->GetDesc( &bufferDesc ) ) )
			return false;
		reflected.byteSize = bufferDesc.Size;
		char szField[96];
		V_snprintf( szField, sizeof( szField ), "|%u;", bufferDesc.Size );
		CUtlString canonical = reflected.name;
		canonical += szField;
		for ( UINT v = 0; v < bufferDesc.Variables; ++v )
		{
			ID3D12ShaderReflectionVariable *pVariable = pBuffer->GetVariableByIndex( v );
			D3D12_SHADER_VARIABLE_DESC variableDesc{};
			D3D12_SHADER_TYPE_DESC typeDesc{};
			if ( !pVariable || FAILED( pVariable->GetDesc( &variableDesc ) ) || !pVariable->GetType() || FAILED( pVariable->GetType()->GetDesc( &typeDesc ) ) )
				return false;
			canonical += variableDesc.Name;
			canonical += ":";
			HashReflectedTypeDX12( pVariable->GetType(), typeDesc, canonical );
			V_snprintf( szField, sizeof( szField ), ":%u:%u;", variableDesc.StartOffset, variableDesc.Size );
			canonical += szField;
			ShaderRecordDX12::NativeCBufferMemberDX12 &member = reflected.members[reflected.members.AddToTail()];
			member.name = variableDesc.Name;
			member.offset = variableDesc.StartOffset;
			member.byteSize = variableDesc.Size;
		}
		if ( reflected.registerSpace == 1 )
		{
			// Engine block layouts are immutable for this bytecode. Keep the
			// per-draw check for the actual stage, material slots and fold payload.
			for ( const dx12native::EngineCBufferLayoutDX12 &engine : dx12native::kEngineCBufferLayouts )
			{
				if ( reflected.name != engine.name )
					continue;
				reflected.engineBlock = true;
				reflected.foldPayload = reflected.name == "DX12ComboFoldPS" || reflected.name == "DX12ComboFoldVS";
				bool matches = engine.stage == ( record->stagePixel ? dx12native::kStagePixel : dx12native::kStageVertex ) &&
					engine.shaderRegister == reflected.shaderRegister && engine.byteSize == reflected.byteSize &&
					engine.memberCount == static_cast<uint32_t>( reflected.members.Count() );
				for ( uint32_t m = 0; matches && m < engine.memberCount; ++m )
					matches = reflected.members[m].name == engine.members[m].name &&
						reflected.members[m].offset == engine.members[m].offset && reflected.members[m].byteSize == engine.members[m].size;
				reflected.engineLayoutMatches = matches;
				break;
			}
		}
		reflected.layoutHash = dx12native::HashString( canonical.Get() );
		record->nativeAbiHash = dx12native::HashBytes( reflected.name.Get(), reflected.name.Length(), record->nativeAbiHash );
		record->nativeAbiHash = ( record->nativeAbiHash ^ reflected.layoutHash ) * dx12native::kFnvPrime;
		record->nativeCBuffers.AddToTail( reflected );
	}
	if ( record->stagePixel )
	{
		// One SV_Target is the ordinary scene output; exactly eight also write the PBR G-buffer (normal, F0 + roughness,
		// environment contribution + specular distance, SSR response, direct specular, specular distance). The last
		// three (four at r_color_precision 1) are attached only while SSR captures (gbuffer_dx12.cpp).
		// Exactly two is a backend-owned MRT pass (the half-resolution volumetric march: in-scattering + view depth);
		// an ordinary draw binding such a shader simply discards the unbound second output.
		UINT targets = 0;
		for ( UINT i = 0; i < shader.OutputParameters; ++i )
		{
			D3D12_SIGNATURE_PARAMETER_DESC output{};
			if ( FAILED( reflection->GetOutputParameterDesc( i, &output ) ) )
				return false;
			targets += output.SystemValueType == D3D_NAME_TARGET;
		}
		if ( targets > 1 && targets != 2 && targets != 8 )
		{
			Warning( "ShaderAPIDX12: native PS declares %u render targets; expected 1, 2 or 8\n", targets );
			return false;
		}
		record->gbuffer = targets == 8;
	}
	record->nativeReflectionReady = true;
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Folds every raster-state field that changes translated bytecode into a translation key
//-----------------------------------------------------------------------------
static uint64_t TranslationStateKey( uint64_t key, const ShaderRasterStateDX12 &raster )
{
	ZoneNamedN( stateKey, "DX12 TranslationStateKey", DX12_DRAW_ZONES_ACTIVE );
	const auto mix = [&]( uint64_t value )
	{
		key ^= value;
		key *= 1099511628211ull;
	};
	for ( uint8_t type : raster.textureTypes )
		mix( type );
	for ( uint8_t wrap : raster.texcoordWrap )
		mix( wrap );
	mix( raster.texcoordMapping );
	mix( raster.projectedTexcoords );
	mix( raster.comparisonPixelSamplers );
	mix( raster.comparisonVertexSamplers );
	mix( raster.clipPlaneMask );
	mix( raster.alphaTest );
	mix( raster.alphaFunction );
	mix( raster.fog );
	mix( raster.fogTableMode );
	mix( raster.primitiveType );
	mix( raster.fillMode );
	mix( raster.shadeMode );
	mix( raster.wFog );
	mix( raster.pointSize );
	mix( raster.pointSprite );
	mix( raster.transformedVertices );
	mix( raster.stabilizeSkyAlpha );
	return key;
}

//-----------------------------------------------------------------------------
// Purpose: Makes the stored translation `key` the record's active variant; false when it was never translated.
//-----------------------------------------------------------------------------
static bool ActivateTranslatedVariant( ShaderRecordDX12 *record, uint64_t key )
{
	if ( record->activeVariantValid && record->activeVariantKey == key )
		return true;
	for ( int index = 0; index < record->variants.Count(); ++index )
	{
		ShaderRecordDX12::Variant &variant = record->variants[index];
		if ( variant.key != key )
			continue;
		record->translated.Swap( variant.result );
		record->inputSignature.Swap( variant.inputSignature );
		V_swap( record->inputSignatureReady, variant.inputSignatureReady );
		record->derived.Swap( variant.derived );
		V_swap( record->activeVariantKey, variant.key );
		record->activeVariantValid = true;
		record->linkageHashValid = false;
		record->constantLayoutValid = false;
		return true;
	}
	return false;
}

static bool TranslateVariant( ShaderRecordDX12 *record, bool pixel, const VertexLayoutDX12 &layout, const ShaderLinkageDX12 *linked, size_t linkedCount, const ShaderRasterStateDX12 &raster, uint64_t key, SignDxbcFnDX12 signer );

//-----------------------------------------------------------------------------
// Purpose: Activates (translating on a miss) the variant of a legacy record for this layout, linkage and raster state
//-----------------------------------------------------------------------------
bool EnsureTranslated( ShaderRecordDX12 *record, bool pixel, const VertexLayoutDX12 &layout, const ShaderLinkageDX12 *linked, size_t linkedCount, uint64_t linkageHash, const ShaderRasterStateDX12 &raster, uint64_t stateKey, SignDxbcFnDX12 signer )
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 EnsureTranslated", DX12_DRAW_ZONES_ACTIVE );
	if ( record->legacyBytecode.IsEmpty() )
		return record->bytecode.Count() >= 4;
	if ( !signer )
		return false;
	uint64_t key = stateKey;
	const auto mix = [&]( uint64_t value )
	{
		key ^= value;
		key *= 1099511628211ull;
	};
	mix( pixel );
	// linkageHash summarizes linked[0..linkedCount); translation still reads the array.
	if ( linkedCount )
		mix( linkageHash );
	if ( ActivateTranslatedVariant( record, key ) )
		return true;
	return TranslateVariant( record, pixel, layout, linked, linkedCount, raster, key, signer );
}

//-----------------------------------------------------------------------------
// Purpose: Translates a legacy record for one variant key and makes it active, parking the previous variant.
//          Out of line: translation locals would otherwise enlarge every caller's stack frame (DrawBuffers is per draw).
//-----------------------------------------------------------------------------
static __declspec( noinline ) bool TranslateVariant( ShaderRecordDX12 *record, bool pixel, const VertexLayoutDX12 &layout, const ShaderLinkageDX12 *linked, size_t linkedCount, const ShaderRasterStateDX12 &raster, uint64_t key, SignDxbcFnDX12 signer )
{
	ZoneNamedN( translationMiss, "DX12 TranslateMiss", DX12_ZONES_ACTIVE );
	ShaderVertexInputDX12 inputs[MAX_VERTEX_INPUTS_DX12] = {};
	for ( uint32_t i = 0; i < layout.inputCount; ++i )
	{
		const char *s = layout.inputs[i].semantic;
		uint32_t usage = 0, index = layout.inputs[i].semanticIndex;
		if ( !V_strcmp( s, "POSITION" ) )
			usage = 0;
		else if ( !V_strcmp( s, "BLENDWEIGHT" ) )
			usage = 1;
		else if ( !V_strcmp( s, "BLENDINDICES" ) )
			usage = 2;
		else if ( !V_strcmp( s, "NORMAL" ) )
			usage = 3;
		else if ( !V_strcmp( s, "PSIZE" ) )
			usage = 4;
		else if ( !V_strcmp( s, "TEXCOORD" ) )
			usage = 5;
		else if ( !V_strcmp( s, "TANGENT" ) )
			usage = 6;
		else if ( !V_strcmp( s, "BINORMAL" ) )
			usage = 7;
		else if ( !V_strcmp( s, "COLOR" ) )
			usage = 10;
		const bool convert = layout.inputs[i].integerToFloat;
		inputs[i] = { usage, index, i, convert ? 1u : 0u, convert ? ( layout.inputs[i].format == DXGI_FORMAT_R16G16_SINT ? 2u : 1u ) : 3u, false };
	}
	ShaderTranslationRequestDX12 request{};
	request.legacyBytes = record->legacyBytecode.Base();
	request.byteCount = record->legacyBytecode.Count();
	request.pixel = pixel;
	request.vertexInputs = inputs;
	request.vertexInputCount = layout.inputCount;
	request.linkedOutputs = linked;
	request.linkedOutputCount = linkedCount;
	request.raster = raster;
	request.centroidTexcoordMask = record->centroidTexcoordMask;
	CShaderTranslatorDX12 translator;
	ShaderTranslationResultDX12 translated;
	CUtlString error;
	if ( !translator.TranslateLegacy( request, signer, translated, error ) )
	{
		Warning( "ShaderAPIDX12: deferred shader translation failed: %s\n", error.Get() );
		return false;
	}
	if ( record->activeVariantValid )
	{
		ShaderRecordDX12::Variant &variant = record->variants[record->variants.AddToTail()];
		variant.key = record->activeVariantKey;
		variant.result.Swap( record->translated );
		variant.inputSignature.Swap( record->inputSignature );
		variant.inputSignatureReady = record->inputSignatureReady;
		variant.derived.Swap( record->derived );
	}
	record->translated.Swap( translated );
	record->activeVariantKey = key;
	record->activeVariantValid = true;
	record->inputSignatureReady = false;
	record->inputSignature.RemoveAll();
	record->derived = {};
	record->linkageHashValid = false;
	record->constantLayoutValid = false;
	return !record->translated.bytecode.IsEmpty();
}

struct CShaderAPIDX12::OcclusionQueryDX12
{
	struct Segment
	{
		Microsoft::WRL::ComPtr<ID3D12Resource> readback;
		int pooledSlot = -1;
		UINT64 offset = 0;
		uint64_t fence = 0;
		bool inResult = false;
	};

	Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap;
	CUtlVector<Segment *> segments;
	Segment *nativeActive = nullptr;
	uint64_t lastUseFence = 0, resultFence = 0, pixels = 0;
	bool active = false, ended = false, error = false, destroyed = false;

	~OcclusionQueryDX12() { segments.PurgeAndDeleteElements(); }
};

//-----------------------------------------------------------------------------
// Purpose: Allocates another readback slot only when all existing slots are still in flight
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::AddOcclusionQuerySegment( OcclusionQueryDX12 *query )
{
	OcclusionQueryDX12::Segment *segment = new OcclusionQueryDX12::Segment;
	// Eight-byte results do not need an entire committed 64 KiB allocation each.
	// Queries own their slots until the last recorded query fence has retired.
	if ( m_pDevice->PerformanceTier() == SHADERAPIDX12_ADAPTER_TIER_LOW &&
		!CommandLine()->CheckParm( "-dx12novramfit" ) )
	{
		const int slot = m_OcclusionReadbackFreeSlots.Count() ? m_OcclusionReadbackFreeSlots.Tail() : m_nOcclusionReadbackSlots;
		const int nPage = slot / OCCLUSION_PAGE_SLOTS;
		if ( nPage >= OCCLUSION_MAX_PAGES )
		{
			delete segment;
			return false;
		}
		if ( !m_OcclusionReadbackPages[nPage] )
		{
			D3D12_HEAP_PROPERTIES properties{};
			properties.Type = D3D12_HEAP_TYPE_READBACK;
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			desc.Width = OCCLUSION_PAGE_BYTES;
			desc.Height = 1;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = 1;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			Microsoft::WRL::ComPtr<ID3D12Resource> page;
			if ( FAILED( CreateCommittedResourceDX12( m_pDevice->NativeDevice(), &properties, D3D12_HEAP_FLAG_NONE, &desc,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS( &page ), "readback", "DX12 occlusion query readback page" ) ) )
			{
				delete segment;
				return false;
			}
			m_OcclusionReadbackPages[nPage] = std::move( page );
		}
		if ( slot == m_nOcclusionReadbackSlots )
			++m_nOcclusionReadbackSlots;
		else
			m_OcclusionReadbackFreeSlots.RemoveMultipleFromTail( 1 );
		segment->readback = m_OcclusionReadbackPages[nPage];
		segment->pooledSlot = slot;
		segment->offset = ( slot % OCCLUSION_PAGE_SLOTS ) * sizeof( uint64_t );
		query->segments.AddToTail( segment );
		return true;
	}
	D3D12_HEAP_PROPERTIES properties{};
	properties.Type = D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = sizeof( uint64_t );
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	if ( FAILED( CreateCommittedResourceDX12( m_pDevice->NativeDevice(), &properties, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS( &segment->readback ), "readback", "DX12 occlusion query readback" ) ) )
	{
		delete segment;
		return false;
	}
	query->segments.AddToTail( segment );
	return true;
}

void CShaderAPIDX12::RecycleOcclusionQuery( OcclusionQueryDX12 *query )
{
	for ( const OcclusionQueryDX12::Segment *segment : query->segments )
	{
		if ( segment->pooledSlot >= 0 )
			m_OcclusionReadbackFreeSlots.AddToTail( segment->pooledSlot );
	}
	delete query;
}

//-----------------------------------------------------------------------------
// Purpose: Creates a query heap and its first reusable readback slot; nullptr on failure
//-----------------------------------------------------------------------------
CShaderAPIDX12::OcclusionQueryDX12 *CShaderAPIDX12::CreateOcclusionQuery()
{
	if ( !m_pDevice || !m_pDevice->NativeDevice() )
		return nullptr;
	OcclusionQueryDX12 *pQuery = new OcclusionQueryDX12;
	D3D12_QUERY_HEAP_DESC heapDesc{};
	heapDesc.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
	heapDesc.Count = 1;
	if ( FAILED( m_pDevice->NativeDevice()->CreateQueryHeap( &heapDesc, IID_PPV_ARGS( &pQuery->heap ) ) ) )
	{
		delete pQuery;
		return nullptr;
	}
	if ( !AddOcclusionQuerySegment( pQuery ) )
	{
		delete pQuery;
		return nullptr;
	}
	return pQuery;
}

namespace shaderapidx12
{
CShaderAPIDX12 *g_pShaderAPIDX12 = nullptr;

//-----------------------------------------------------------------------------
// Purpose: Snapshot shader names are interned so snapshot copies and comparisons avoid string allocation.
//          The pool only grows; returned pointers stay valid for the module lifetime.
//-----------------------------------------------------------------------------
InternedNameDX12 InternShaderNameDX12( const char *pszName )
{
	if ( !pszName || !*pszName )
		return {};
	static CUtlSymbolTableMT s_Table( 0, 64, false );
	return InternedNameDX12{ s_Table.String( s_Table.AddString( pszName ) ) };
}
//-----------------------------------------------------------------------------
// Purpose: Current material context guard for the resource-wide sampler bias. Material
//          textures can be shared by VGUI and world/model materials, so allocation
//          metadata alone is not sufficient to keep UI draws unbiased.
//-----------------------------------------------------------------------------
static bool IsUpscalerLodBiasMaterialEligible( const IMaterial *pMaterial )
{
	if ( !pMaterial )
		return false;
	const char *group = pMaterial->GetTextureGroupName();
	if ( !group || ( V_stricmp( group, TEXTURE_GROUP_WORLD ) && V_stricmp( group, TEXTURE_GROUP_MODEL ) ) )
		return false;
	const char *name = pMaterial->GetName();
	if ( !name )
		return false;
	return V_strnicmp( name, "vgui/", 5 ) && V_strnicmp( name, "hud/", 4 ) && V_strnicmp( name, "sprites/", 8 ) &&
		V_strnicmp( name, "ui/", 3 ) && V_strnicmp( name, "_rt_", 4 );
}

// The stock x64 runtime appends DrawMesh at slot 71 on both CMaterial and CMaterialSubRect.
// The owned host does not implement this private layout.
class IStockMaterialDrawDX12 : public IMaterial
{
public:
	virtual int GetReferenceCount() const = 0;
	virtual void SetEnumerationID( int ) = 0;
	virtual void SetNeedsWhiteLightmap( bool ) = 0;
	virtual bool GetNeedsWhiteLightmap() const = 0;
	virtual void Uncache( bool ) = 0;
	virtual void Precache() = 0;
	virtual bool PrecacheVars( KeyValues *, KeyValues *, void *, int ) = 0;
	virtual void ReloadTextures() = 0;
	virtual void SetMinLightmapPageID( int ) = 0;
	virtual void SetMaxLightmapPageID( int ) = 0;
	virtual int GetMinLightmapPageID() const = 0;
	virtual int GetMaxLightmapPageID() const = 0;
	virtual void *GetShader() const = 0;
	virtual bool IsPrecachedVars() const = 0;
	virtual void DrawMesh( VertexCompressionType_t ) = 0;
};

//-----------------------------------------------------------------------------
// Purpose: Constructor
//-----------------------------------------------------------------------------
CShaderAPIDX12::CShaderAPIDX12()
{
	for ( VMatrix &m : m_Matrices )
		m.Identity();
	// Every slot (engine and backend G-buffer attachments) starts unbound; texture handle 0 would otherwise be a bound target.
	for ( ShaderAPITextureHandle_t &target : m_RenderTargets )
		target = SHADER_RENDERTARGET_NONE;
	m_RenderTargets[0] = SHADER_RENDERTARGET_BACKBUFFER;
	ResetNativeState();
	g_pShaderAPIDX12 = this;
}

//-----------------------------------------------------------------------------
// Purpose: Destructor; releases device resources and every owned record
//-----------------------------------------------------------------------------
CShaderAPIDX12::~CShaderAPIDX12()
{
	ShutdownDeviceResources();
	PurgeScreenSpacePackets();
	m_DynamicMeshes.PurgeAndDeleteElements();
	delete m_pFlexMesh;
	m_pFlexMesh = nullptr;
	if ( g_pShaderAPIDX12 == this )
		g_pShaderAPIDX12 = nullptr;
	FOR_EACH_HASHTABLE( m_Textures, entry )
	{
		delete m_Textures[entry];
	}
	FOR_EACH_HASHTABLE( m_NamedShaderCombos, entry )
	{
		delete m_NamedShaderCombos[entry];
	}
	FOR_EACH_HASHTABLE( m_NamedShaderRecords, entry )
	{
		delete m_NamedShaderRecords[entry]->record;
		delete m_NamedShaderRecords[entry];
	}
	FOR_EACH_HASHTABLE( m_NamedShaderFiles, entry )
	{
		delete m_NamedShaderFiles[entry];
	}
	m_ExtraShaderFiles.PurgeAndDeleteElements();
	for ( uint32_t entry = m_FixedShaders.FirstInorder(); entry != m_FixedShaders.InvalidIndex(); entry = m_FixedShaders.NextInorder( entry ) )
	{
		delete m_FixedShaders[entry];
	}
	if ( m_pDebugTextureEntries )
		m_pDebugTextureEntries->deleteThis();
}

ShaderVcsFile *CShaderAPIDX12::OpenNamedShader( const char *pszName, bool bPixel )
{
	CUtlString fileKey( bPixel ? "p:" : "v:" );
	fileKey.Append( pszName );
	UtlHashHandle_t hShaderFile = m_NamedShaderFiles.Find( fileKey.String() );
	if ( hShaderFile == m_NamedShaderFiles.InvalidHandle() )
	{
		ShaderVcsFile *pNewFile = new ShaderVcsFile;
		CUtlString error;
		if ( !pNewFile->Open( *g_pShaderDeviceMgrDX12->HostFileSystem(), pszName,
		         bPixel ? VcsStage::Pixel : VcsStage::Vertex, error ) )
		{
			Warning( "ShaderAPIDX12: unable to load named shader %s: %s\n", pszName, error.Get() );
			delete pNewFile;
			m_NamedShaderFiles.Insert( fileKey.String(), nullptr );
			return nullptr;
		}
		// -dx12shaderlog: one line per named shader file, stating which VCS path won (shaders/vsh|psh native or
		// shaders/fxc legacy). Development diagnostic; files open once, so this never runs per draw.
		static const bool s_bLogNamedShaders = CommandLine() && CommandLine()->CheckParm( "-dx12shaderlog" );
		if ( s_bLogNamedShaders )
			Msg( "ShaderAPIDX12: %s shader %s from %s\n", bPixel ? "pixel" : "vertex", pszName, pNewFile->Path() );
		hShaderFile = m_NamedShaderFiles.Insert( fileKey.String(), pNewFile );
	}
	return m_NamedShaderFiles[hShaderFile];
}

const CShaderAPIDX12::ExtraShaderDX12 *CShaderAPIDX12::ResolveExtraShader( const char *pName, int nStaticIndex,
    VcsStage stage )
{
	if ( !*pName )
		return nullptr;
	const InternedNameDX12 name = InternShaderNameDX12( pName );
	const ExtraShaderDX12 *sameFile = nullptr;
	for ( int i = 0; i < m_ExtraShaders.Count(); ++i )
	{
		const ExtraShaderDX12 &cached = m_ExtraShaders[i];
		if ( cached.name == name && cached.stage == stage )
		{
			if ( cached.staticIndex == nStaticIndex )
				return &cached;
			sameFile = &cached;
		}
	}

	ExtraShaderDX12 &record = m_ExtraShaders[m_ExtraShaders.AddToTail()];
	record.name = name;
	record.staticIndex = nStaticIndex;
	record.stage = stage;
	CUtlString error;
	if ( sameFile )
		record.file = sameFile->file;
	else
	{
		auto *file = new ShaderVcsFile;
		if ( !file->Open( *g_pShaderDeviceMgrDX12->HostFileSystem(), pName, stage, error ) )
		{
			Warning( "ShaderAPIDX12: unable to load graphics stage %s: %s\n", pName, error.Get() );
			delete file;
			return &record;
		}
		m_ExtraShaderFiles.AddToTail( file );
		record.file = file;
		static const bool s_bLogNamedShaders = CommandLine() && CommandLine()->CheckParm( "-dx12shaderlog" );
		if ( s_bLogNamedShaders )
			Msg( "ShaderAPIDX12: %s shader %s from %s\n", kVcsStageNames[static_cast<int>( stage )], pName, file->Path() );
	}
	if ( !record.file )
		return &record;
	const uint32_t combo = static_cast<uint32_t>( nStaticIndex );
	const VcsPayload *pPayload = record.file->LoadStaticCombo( combo, error ) ?
	    record.file->DynamicPayload( combo, 0 ) :
	    nullptr;
	if ( !pPayload )
	{
		Warning( "ShaderAPIDX12: %s static %d combo zero unavailable: %s\n", pName, nStaticIndex, error.Get() );
		return &record;
	}

	const D3D12_SHADER_BYTECODE code{ pPayload->tokens.Base(), static_cast<SIZE_T>( pPayload->tokens.Count() ) };
	Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
	D3D12_SHADER_DESC desc{};
	ExtraStageReflectionDX12 extra;
	if ( FAILED( ReflectShaderDX12( code.pShaderBytecode, code.BytecodeLength, &reflection ) ) ||
	    FAILED( reflection->GetDesc( &desc ) ) || !ReflectExtraStageDX12( *reflection.Get(), desc, extra ) )
	{
		Warning( "ShaderAPIDX12: invalid native graphics stage %s static %d\n", pName, nStaticIndex );
		return &record;
	}
	record.bytecode = code;
	record.floatRegisters = extra.floatRegisters;
	record.inputControlPoints = extra.inputControlPoints;
	return &record;
}

static bool ReflectRecordInputsDX12( ShaderRecordDX12 *record );

// Both the loading pass and the draw must address the same physical twin.
static bool HighresShaderName( const char *name, bool pixel, char (&out)[256] )
{
	const char *marker = V_strstr( name, "_shadowmap_" );
	const char *stage = marker ? marker : V_strrchr( name, '_' );
	if ( !stage ) return false;
	const bool retail = pixel ? !V_strcmp( name, "l4d2_lightmappedgeneric_ps20b" ) || !V_strcmp( name, "l4d2_water_ps20b" ) :
		!V_strcmp( name, "l4d2_lightmappedgeneric_vs20" ) || !V_strcmp( name, "l4d2_water_vs20" );
	const char *suffix = retail ? ( pixel ? "_ps51" : "_vs51" ) : marker ? marker + sizeof( "_shadowmap" ) - 1 : stage;
	const int len = V_snprintf( out, sizeof( out ), "%.*s_highres%s", int( stage - name ), name, suffix );
	return len > 0 && len < int( sizeof( out ) );
}

// The map-load owner transaction has drained queued material work. Snapshots
// already contain the static choices made by the shader DLL; each VCS static
// record contains all of its dynamic payloads, including skipped indices.
void CShaderAPIDX12::WarmLevelShaderCombos()
{
	if ( !g_pShaderDeviceMgrDX12 || !g_pShaderDeviceMgrDX12->HostFileSystem() )
		return;
	// Non-GameUI loads and short progress sequences take the same owner barrier.
	unsigned done, total;
	m_Pipeline.WarmRecipes( UINT_MAX, done, total );
	m_Pipeline.WarmMaterialLayouts();
	const uint64_t before = g_FirstUse.decodes.load();
	const double start = Plat_FloatTime();
	ReleaseLevelShaderPins();
	// Provider discovery (including NGX init) and native AA compilation do
	// not need a view. Keep history, feature dimensions and jitter draw-owned.
	ConVarRef upscaleMode( "r_upscaler", true );
	if ( upscaleMode.IsValid() && upscaleMode.GetInt() && m_pDevice->SceneSampleCount() == 1 )
	{
		ProbeUpscalerCapabilities();
		auto kind = m_Upscaler.Resolve( upscaleMode.GetInt() );
		if ( m_Upscaler.Initialized() && ( kind == UpscalerKindDX12::SmaaT2x || kind == UpscalerKindDX12::Taau ) )
			m_Upscaler.EnsureNativeAAPipelines( kind );
	}
	ConVarRef motion( "r_motionvectors", true );
	if ( motion.IsValid() && motion.GetBool() )
		EnsureMotionShaders();
	EnsureClearPrograms( 1 );
	EnsureBlitPrograms( BlitEncodeDX12::None );
	std::map<ShaderVcsFile *, std::vector<uint32_t>> statics;
	CUtlHashtable<NamedShaderKey, ShaderVcsFile *, NamedShaderHash, NamedShaderEqual, NamedShaderKeyView> requests;
	const auto request = [&]( const char *name, bool pixel, int index ) -> ShaderVcsFile *
	{
		const NamedShaderKeyView key{ name, index, -1, pixel };
		auto found = requests.Find( key );
		if ( found != requests.InvalidHandle() ) return requests[found];
		ShaderVcsFile *file = OpenNamedShader( name, pixel );
		requests.Insert( key, file );
		if ( file )
		{
			const bool native = V_strnicmp( file->Path(), "shaders/fxc/", 12 ) != 0;
			m_LevelShaderFiles.InsertOrReplace( file, native );
			ComboFoldProjectionDX12 projection{};
			const auto *fold = file->ComboFold();
			if ( !fold || ProjectComboFoldDX12( *fold, index, 0, projection ) )
				statics[file].push_back( fold ? projection.staticIndex : uint32_t( index ) );
		}
		return file;
	};
	FOR_EACH_HASHTABLE( m_NamedShaderReferences, entry )
	{
		const NamedShaderKey &key = m_NamedShaderReferences.Key( entry );
		if ( !m_NamedShaderReferences[entry] || key.staticIndex < 0 )
			continue;
		const char *name = key.name.String();
		ShaderVcsFile *file = request( name, key.pixel, key.staticIndex );
		if ( !file ) continue;
		if ( !V_strcmp( name, "pbr_model_ps51" ) )
		{
			request( "pbr_model_depthprepass_ps51", true, key.staticIndex );
			if ( ( key.staticIndex / kModelAlphaTestStride ) % 2 )
				request( name, true, key.staticIndex - kModelAlphaTestStride );
		}
		if ( !V_strcmp( name, "pbr_world_ps51" ) || !V_strcmp( name, "pbr_world_highres_ps51" ) )
			request( "pbr_world_depthprepass_ps51", true, key.staticIndex );
		if ( !m_pDevice->Highres().EnhancedMap() ) continue;
		char highres[256], early[256];
		if ( !file->HighresAbi() && HighresShaderName( name, key.pixel, highres ) )
		{
			// Not all material stages are lightmap receivers.
			char path[320];
			V_snprintf( path, sizeof( path ), "shaders/%s/%s.vcs", key.pixel ? "psh" : "vsh", highres );
			if ( g_pShaderDeviceMgrDX12->HostFileSystem()->FileExists( path, "GAME" ) )
			{
				file = request( highres, key.pixel, key.staticIndex );
				name = highres;
			}
		}
		if ( key.pixel && file && file->EarlyDepthTwin() )
		{
			const char *stage = V_strrchr( name, '_' );
			if ( stage && V_snprintf( early, sizeof( early ), "%.*s_earlydepth%s", int( stage - name ), name, stage ) < int( sizeof( early ) ) )
				request( early, true, key.staticIndex );
		}
	}
	// Procedural detail and damage effects need not have a material snapshot yet.
	static const struct { const char *name; bool pixel; } effects[] =
	{
		{ "terror_post_prepare_ps20b", true }, { "terror_engine_post_ps20b", true },
		{ "screenspaceeffect_vs20", false }
	};
	for ( const auto &effect : effects )
	{
		ShaderVcsFile *file = OpenNamedShader( effect.name, effect.pixel );
		if ( !file ) continue;
		m_LevelShaderFiles.InsertOrReplace( file, true );
		uint32_t index;
		for ( size_t n = 0; file->StaticComboIndex( n, index ); ++n )
			statics[file].push_back( index );
	}
	// Direct passes and late-spawned model materials need not have a snapshot
	// at this point. In particular one model VS static block contains all
	// compression/skinning/morph dynamics: first-draw decoding can take >30 ms.
	if ( m_pDevice->Highres().EnhancedMap() )
	{
		static const struct { const char *name; bool pixel; } passes[] =
		{
			{ "pbr_model_vs51", false },
			{ "depthwrite_instanced_vs51", false },
			{ "shadow_depth_restore_vs51", false }, { "shadow_depth_restore_ps51", true },
			{ "shadow_sky_depth_vs51", false }, { "shadow_sky_clip_ps51", true },
			{ "dx12_detailshadowlit_vs51", false }, { "dx12_detailshadowlit_ps51", true },
			{ "flashlight_bounce_vs51", false }, { "flashlight_bounce_ps51", true }
		};
		for ( const auto &pass : passes )
		{
			auto *file = OpenNamedShader( pass.name, pass.pixel );
			if ( !file || file->ComboFold() ) continue;
			uint32_t index;
			for ( size_t i = 0; file->StaticComboIndex( i, index ); ++i )
				request( pass.name, pass.pixel, int( index ) );
		}
	}
	// Each worker owns one file's cache. Only decode reachable physical statics.
	std::vector<decltype( statics )::value_type *> files;
	for ( auto &job : statics )
	{
		auto &indices = job.second;
		std::sort( indices.begin(), indices.end() );
		indices.erase( std::unique( indices.begin(), indices.end() ), indices.end() );
		files.push_back( &job );
	}
	std::atomic<int> next{ 0 };
	const auto work = [&] {
		CUtlString error;
		for ( size_t i = next++; i < files.size(); i = next++ )
			for ( auto index : files[i]->second ) files[i]->first->LoadStaticCombo( index, error );
	};
	std::thread workers[5];
	try
	{
		const unsigned cores = std::thread::hardware_concurrency();
		for ( unsigned i = 0; i < ARRAYSIZE( workers ) && i + 1 < files.size() && i + 1 < cores; ++i )
			workers[i] = std::thread( work );
	}
	catch ( const std::system_error & ) {} // Loading owner drains the remaining work.
	work();
	for ( std::thread &worker : workers )
		if ( worker.joinable() )
			worker.join();
	// Resolve only the material's authored statics, not every record decoded
	// above for late-spawning effects. Skip holes in the compiler's combo grid.
	FOR_EACH_HASHTABLE( requests, it )
	{
		ShaderVcsFile *file = requests[it];
		if ( !file || !m_LevelShaderFiles.Element( m_LevelShaderFiles.Find( file ) ) ) continue;
		const NamedShaderKey &key = requests.Key( it );
		const ComboFoldTableDX12 *fold = file->ComboFold();
		const unsigned dynamics = fold ? fold->originalDynamicCount : file->DynamicComboCount();
		for ( unsigned d = 0; d < dynamics; ++d )
		{
			ComboFoldProjectionDX12 p{};
			if ( fold && !ProjectComboFoldDX12( *fold, key.staticIndex, d, p ) ) continue;
			auto *payload = file->DynamicPayload( fold ? p.staticIndex : key.staticIndex, fold ? p.dynamicIndex : d );
			if ( !payload || ( file->TotalComboCount() > 16 && !m_Pipeline.ObservedShader( payload->tokens.Base(), payload->tokens.Count() ) ) ) continue;
			if ( auto *record = ResolveNamedShader( key.name.String(), key.pixel, key.staticIndex, d ) )
			{
				if ( record->legacyBytecode.IsEmpty() ) ReflectRecordInputsDX12( record );
				m_NamedShaderCombos[m_NamedComboHints[key.pixel]]->owner->pinEpoch = m_LevelPinEpoch;
			}
		}
	}
	FOR_EACH_HASHTABLE( m_NamedShaderCombos, it )
	{
		const NamedShaderKey &key = m_NamedShaderCombos.Key( it );
		const auto *combo = m_NamedShaderCombos[it];
		if ( !key.pixel || !combo || combo->owner->pinEpoch != m_LevelPinEpoch ) continue;
		NamedShaderKeyView twin = key;
		const bool cutout = !V_strcmp( twin.name, "pbr_model_ps51" ) && ( twin.staticIndex / kModelAlphaTestStride ) % 2;
		char early[256];
		if ( cutout )
			twin.staticIndex -= kModelAlphaTestStride;
		else if ( combo->Record()->nativeEarlyDepthTwin )
		{
			const char *stage = V_strrchr( twin.name, '_' );
			if ( !stage || V_snprintf( early, sizeof( early ), "%.*s_earlydepth%s", int( stage - twin.name ), twin.name, stage ) >= int( sizeof( early ) ) ) continue;
			twin.name = early;
		}
		else continue;
		auto h = m_NamedShaderCombos.Find( twin );
		if ( h != m_NamedShaderCombos.InvalidHandle() && m_NamedShaderCombos[h] )
			m_Pipeline.WarmPixelVariant( combo->Record()->Bytecode(), m_NamedShaderCombos[h]->Record()->Bytecode(), cutout );
	}
	Msg( "DX12 level shader warmup: %llu canonical records in %.2f ms\n", g_FirstUse.decodes.load() - before, ( Plat_FloatTime() - start ) * 1000.0 );
}

//-----------------------------------------------------------------------------
// Purpose: Loads (once per file) and creates the record of one named VCS shader combo
//-----------------------------------------------------------------------------
ShaderRecordDX12 *CShaderAPIDX12::ResolveNamedShader( const char *pszName, bool bPixel, int nStaticIndex, int nDynamicIndex )
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 ResolveNamedShader", DX12_DRAW_ZONES_ACTIVE );
	if ( !g_pShaderDeviceMgrDX12 || !g_pShaderDeviceMgrDX12->HostFileSystem() || !*pszName )
		return nullptr;
	const NamedShaderKeyView referenceKey{ pszName, nStaticIndex, -1, bPixel };
	UtlHashHandle_t &hReference = m_NamedReferenceHints[bPixel ? 1 : 0];
	if ( !m_NamedShaderReferences.IsValidHandle( hReference ) || !NamedShaderEqual()( m_NamedShaderReferences.Key( hReference ), referenceKey ) )
		hReference = m_NamedShaderReferences.Insert( referenceKey, true );
	m_NamedShaderReferences[hReference] = true;
	const NamedShaderKeyView key{ pszName, nStaticIndex, nDynamicIndex, bPixel };
	UtlHashHandle_t &hFound = m_NamedComboHints[bPixel ? 1 : 0];
	if ( !m_NamedShaderCombos.IsValidHandle( hFound ) || !NamedShaderEqual()( m_NamedShaderCombos.Key( hFound ), key ) )
		hFound = m_NamedShaderCombos.Find( key );
	if ( hFound != m_NamedShaderCombos.InvalidHandle() )
		return m_NamedShaderCombos[hFound] ? m_NamedShaderCombos[hFound]->Record() : nullptr;
	ShaderFirstUseTrace trace( pszName );
	hFound = m_NamedShaderCombos.Insert( key, nullptr );
	ShaderVcsFile *pFile = OpenNamedShader( pszName, bPixel );
	if ( !pFile )
		return nullptr;
	const ComboFoldTableDX12 *foldTable = pFile->ComboFold();
	const int nDynamic = foldTable ? nDynamicIndex : MAX( 0, nDynamicIndex );
	ComboFoldProjectionDX12 projection{};
	if ( foldTable && !ProjectComboFoldDX12( *foldTable, nStaticIndex, nDynamicIndex, projection ) )
	{
		Warning( "ShaderAPIDX12: folded shader %s has invalid static %d / dynamic %d combo\n", pszName, nStaticIndex, nDynamicIndex );
		return nullptr;
	}
	const uint32_t nativeStatic = foldTable ? projection.staticIndex : uint32_t( nStaticIndex );
	const uint32_t nativeDynamic = foldTable ? projection.dynamicIndex : uint32_t( nDynamic );
	const NamedShaderKeyView nativeKey{ pszName, int( nativeStatic ), int( nativeDynamic ), bPixel };
	const auto remember = [&]( NamedShaderRecordDX12 *owner ) -> ShaderRecordDX12 *
	{
		NamedShaderComboDX12 *combo = new NamedShaderComboDX12;
		combo->owner = owner; combo->folded = foldTable != nullptr;
		combo->projection = projection; combo->version = ++m_nComboFoldVersion;
		++owner->references;
		hFound = m_NamedShaderCombos.Find( key );
		m_NamedShaderCombos[hFound] = combo;
		return owner->record;
	};
	const UtlHashHandle_t existingRecord = m_NamedShaderRecords.Find( nativeKey );
	if ( existingRecord != m_NamedShaderRecords.InvalidHandle() )
		return remember( m_NamedShaderRecords[existingRecord] );
	if ( nStaticIndex < 0 || nativeDynamic >= pFile->DynamicComboCount() ||
		( foldTable && ( pFile->DynamicComboCount() != foldTable->nativeDynamicCount ||
			uint64_t( foldTable->nativeStaticCount ) * foldTable->nativeDynamicCount != pFile->TotalComboCount() ||
			nativeStatic >= pFile->TotalComboCount() ) ) )
	{
		Warning( "ShaderAPIDX12: shader %s has invalid static %d / dynamic %d combo\n", pszName, nStaticIndex, nDynamic );
		return nullptr;
	}
	CUtlString error;
	if ( !pFile->LoadStaticCombo( nativeStatic, error ) )
	{
		Warning( "ShaderAPIDX12: shader %s combo decode failed: %s\n", pszName, error.Get() );
		return nullptr;
	}
	const VcsPayload *pPayload = pFile->DynamicPayload( nativeStatic, nativeDynamic );
	if ( !pPayload )
	{
		Warning( "ShaderAPIDX12: shader %s missing static %d / dynamic %d combo\n", pszName, nStaticIndex, nDynamic );
		return nullptr;
	}

	class ShaderBufferView final : public IShaderBuffer
	{
	public:
		explicit ShaderBufferView( const VcsPayload &payload )
		    : m_Payload( payload ) {}

		size_t GetSize() const override { return m_Payload.tokens.Count(); }

		const void *GetBits() const override { return m_Payload.tokens.Base(); }

		void Release() override { Assert( 0 ); }

	private:
		const VcsPayload &m_Payload;
	} buffer( *pPayload );

	ShaderRecordDX12 *pRecord = bPixel ? reinterpret_cast<ShaderRecordDX12 *>( m_pDevice->CreatePixelShader( &buffer ) ) : reinterpret_cast<ShaderRecordDX12 *>( m_pDevice->CreateVertexShader( &buffer ) );
	if ( !pRecord )
	{
		Warning( "ShaderAPIDX12: failed to create %s shader %s combo %d/%d\n", bPixel ? "pixel" : "vertex", pszName, nStaticIndex, nDynamic );
		return nullptr;
	}
	const bool restoreShader = !V_strcmp( pszName, "shadow_depth_restore_vs51" ) || !V_strcmp( pszName, "shadow_depth_restore_ps51" );
	const bool instancedCaster = !bPixel && !V_strcmp( pszName, "depthwrite_instanced_vs51" );
	if ( ( restoreShader || instancedCaster ) && ( !pRecord->legacyBytecode.IsEmpty() ||
		( restoreShader ? !ValidateShadowDepthRestoreShaderDX12( pRecord->Bytecode(), bPixel ) : !ValidateInstancedCasterShaderDX12( pRecord->Bytecode() ) ) ) )
	{
		if ( bPixel ) m_pDevice->DestroyPixelShader( reinterpret_cast<PixelShaderHandle_t>( pRecord ) );
		else m_pDevice->DestroyVertexShader( reinterpret_cast<VertexShaderHandle_t>( pRecord ) );
		m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_SHADER_UNAVAILABLE );
		return nullptr;
	}
	pRecord->centroidTexcoordMask = pFile->CentroidMask();
	pRecord->lightmapSamplerMask = pFile->LightmapSamplerMask();
	pRecord->highresAbi = pFile->HighresAbi();
	pRecord->samplerRolesReady = pFile->SamplerRolesReady();
	pRecord->nativeCasterTwin = pFile->NativeCasterTwin();
	pRecord->nativeEarlyDepthTwin = pFile->EarlyDepthTwin();
	if ( !pRecord->legacyBytecode.IsEmpty() && ( pRecord->highresAbi || pRecord->lightmapSamplerMask ) )
	{
		if ( bPixel ) m_pDevice->DestroyPixelShader( reinterpret_cast<PixelShaderHandle_t>( pRecord ) );
		else m_pDevice->DestroyVertexShader( reinterpret_cast<VertexShaderHandle_t>( pRecord ) );
		return nullptr;
	}
	pRecord->nativeReflectionReady = false;
	NamedShaderRecordDX12 *owner = new NamedShaderRecordDX12( nativeKey, pRecord );
	m_NamedShaderRecords.Insert( nativeKey, owner );
	return remember( owner );
}

//-----------------------------------------------------------------------------
// Purpose: ResolveNamedShader for the active snapshot, memoized per snapshot/dynamic index
//-----------------------------------------------------------------------------
ShaderRecordDX12 *CShaderAPIDX12::ResolveActiveNamedShader( bool bPixel, int nDynamicIndex )
{
	m_BoundNamedCombos[bPixel ? 1 : 0] = nullptr;
	const char *pszName = ( bPixel ? m_ActiveSnapshot.pixelShaderName : m_ActiveSnapshot.vertexShaderName ).c_str();
	const int nStaticIndex = bPixel ? m_ActiveSnapshot.staticPixelIndex : m_ActiveSnapshot.staticVertexIndex;
	if ( m_pDevice && m_pDevice->Highres().EnhancedMap() && !m_pDevice->Lighting().ShadowPassActive() &&
		!( m_RenderingInts[INT_RENDERPARM_DX12_VIEW_FLAGS] & DX12_VIEW_FLAG_REFLECTION ) )
	{
		// The snapshot fixes shader names, static combos and cutout state. The
		// only additional routing input is early depth (PS) or receiver ABI (VS).
		const auto *bound = reinterpret_cast<const ShaderRecordDX12 *>( m_hBoundPS );
		const bool route = bPixel ? CanUseEarlyDepthDX12( m_ActiveSnapshot.alphaTest, m_ActiveSnapshot.alphaToCoverage, m_bAlphaToCoverage ) :
			bound && ( bound->lightmapSamplerMask || bound->highresAbi );
		auto &cache = m_HighresResolveCache[bPixel][route];
		auto &entry = cache[Mix32HashFunctor()( uint32( m_hActiveSnapshotId ) * 0x9E3779B1u ^ uint32( nDynamicIndex ) ) % ARRAYSIZE( cache )];
		if ( m_hActiveSnapshotId >= 0 && entry.snapshot == m_hActiveSnapshotId && entry.dynamicIndex == nDynamicIndex &&
			entry.epoch == m_nNamedResolveEpoch && entry.referenceEpoch == m_nNamedReferenceEpoch )
		{
			m_BoundNamedCombos[bPixel] = entry.combo;
			return entry.record;
		}
		ShaderRecordDX12 *record = ResolveNamedShader( pszName, bPixel, nStaticIndex, nDynamicIndex );
		char highresName[256];
		const ShaderRecordDX12 *pixel = bPixel ? record : reinterpret_cast<ShaderRecordDX12 *>( m_hBoundPS );
		// L4D2 water takes its native twin in every combo: the twin carries the physically based water shading
		// (stdshaders_dx12/native_src/water_pbr.hlsli), not only the lightmap-reading $basetexture/$lightmapwaterfog cells.
		const bool l4d2LegacyReceiver = bPixel &&
			( !V_strcmp( pszName, "l4d2_lightmappedgeneric_ps20b" ) || !V_strcmp( pszName, "l4d2_water_ps20b" ) );
		const bool needsHighres = l4d2LegacyReceiver || ( pixel && ( pixel->lightmapSamplerMask || pixel->highresAbi ) );
		if ( needsHighres && record && !record->highresAbi )
		{
			record = HighresShaderName( pszName, bPixel, highresName ) ? ResolveNamedShader( highresName, bPixel, nStaticIndex, nDynamicIndex ) : nullptr;
			pszName = highresName;
			if ( !record || !record->highresAbi || !record->legacyBytecode.IsEmpty() )
			{
				m_pDevice->Highres().DisableMap( "required native highres shader variant unavailable" );
				return nullptr;
			}
		}
		if ( bPixel && record && record->nativeEarlyDepthTwin && route )
		{
			// Metadata admits only audited no-kill/no-depth-output twins. Never force
			// early depth updates on runtime cutout or alpha-to-coverage draws.
			const char *stage = V_strrchr( pszName, '_' );
			char earlyName[256];
			const int length = stage ? V_snprintf( earlyName, sizeof( earlyName ), "%.*s_earlydepth%s",
				int( stage - pszName ), pszName, stage ) : -1;
			record = length > 0 && length < int( sizeof( earlyName ) ) ?
				ResolveNamedShader( earlyName, true, nStaticIndex, nDynamicIndex ) : nullptr;
			if ( !record || !record->highresAbi || !record->legacyBytecode.IsEmpty() )
			{
				m_pDevice->Highres().DisableMap( "required native early-depth shader variant unavailable" );
				return nullptr;
			}
		}
		if ( record )
		{
			auto *combo = m_NamedShaderCombos[m_NamedComboHints[bPixel]];
			m_BoundNamedCombos[bPixel] = combo;
			if ( m_hActiveSnapshotId >= 0 )
				entry = { m_hActiveSnapshotId, nDynamicIndex, m_nNamedResolveEpoch, record, combo, 0, m_nNamedReferenceEpoch };
		}
		return record;
	}
	if ( m_pDevice && m_pDevice->Lighting().ShadowPassActive() )
	{
		if ( bPixel && !m_ActiveSnapshot.alphaTest )
			return nullptr; // Opaque casters never need a receiver/cutout pixel shader.
		const char *marker = V_strstr( pszName, "_shadowmap_" );
		size_t markerLength = sizeof( "_shadowmap_" ) - 1;
		if ( !marker )
		{
			marker = V_strstr( pszName, "_highres_" );
			markerLength = sizeof( "_highres_" ) - 1;
			if ( marker )
			{
				ShaderRecordDX12 *native = ResolveNamedShader( pszName, bPixel, nStaticIndex, nDynamicIndex );
				if ( !native || !native->legacyBytecode.IsEmpty() )
				{
					m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_SHADER_UNAVAILABLE );
					return nullptr;
				}
				if ( !native->nativeCasterTwin )
				{
					// Enhanced-only opaque editor VS is already resource-free and has
					// the real model/clip transforms; do not invent an ordinary twin.
					if ( bPixel || native->lightingAbi )
					{
						m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_SHADER_UNAVAILABLE );
						return nullptr;
					}
					m_BoundNamedCombos[0] = m_NamedShaderCombos[m_NamedComboHints[0]];
					return native;
				}
			}
		}
		if ( marker )
		{
			// Retain the real native ordinary cutout stage, with identical combo indices.
			char ordinaryName[256];
			const int length = V_snprintf( ordinaryName, sizeof( ordinaryName ), "%.*s_%s",
				int( marker - pszName ), pszName, marker + markerLength );
			ShaderRecordDX12 *record = length > 0 && length < int( sizeof( ordinaryName ) ) ?
				ResolveNamedShader( ordinaryName, bPixel, nStaticIndex, nDynamicIndex ) : nullptr;
			if ( record ) m_BoundNamedCombos[bPixel ? 1 : 0] = m_NamedShaderCombos[m_NamedComboHints[bPixel ? 1 : 0]];
			if ( !record || !record->legacyBytecode.IsEmpty() || record->lightingAbi || record->highresAbi )
			{
				m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_SHADER_UNAVAILABLE );
				return nullptr;
			}
			return record;
		}
	}
	if ( m_hActiveSnapshotId < 0 )
	{
		ShaderRecordDX12 *record = ResolveNamedShader( pszName, bPixel, nStaticIndex, nDynamicIndex );
		if ( record ) m_BoundNamedCombos[bPixel ? 1 : 0] = m_NamedShaderCombos[m_NamedComboHints[bPixel ? 1 : 0]];
		return record;
	}
	NamedResolveEntryDX12( &cache )[1024] = m_NamedResolveCache[bPixel ? 1 : 0];
	NamedResolveEntryDX12 &entry = cache[Mix32HashFunctor()( static_cast<uint32_t>( m_hActiveSnapshotId ) * 0x9E3779B1u ^ static_cast<uint32_t>( nDynamicIndex ) ) & ( ARRAYSIZE( cache ) - 1 )];
	if ( entry.record && entry.epoch == m_nNamedResolveEpoch && entry.snapshot == m_hActiveSnapshotId && entry.dynamicIndex == nDynamicIndex )
	{
		m_BoundNamedCombos[bPixel ? 1 : 0] = entry.combo;
		if ( entry.referenceEpoch == m_nNamedReferenceEpoch )
			return entry.record;
		// Reference marks were cleared: re-mark through the remembered handle (hints can move on rehash, so verify the key).
		const NamedShaderKeyView referenceKey{ pszName, nStaticIndex, -1, bPixel };
		if ( m_NamedShaderReferences.IsValidHandle( entry.reference ) && NamedShaderEqual()( m_NamedShaderReferences.Key( entry.reference ), referenceKey ) )
		{
			m_NamedShaderReferences[entry.reference] = true;
			entry.referenceEpoch = m_nNamedReferenceEpoch;
			return entry.record;
		}
	}
	ShaderRecordDX12 *pRecord = ResolveNamedShader( pszName, bPixel, nStaticIndex, nDynamicIndex );
	// Failures are not cached: they may depend on device or filesystem availability.
	NamedShaderComboDX12 *combo = pRecord ? m_NamedShaderCombos[m_NamedComboHints[bPixel ? 1 : 0]] : nullptr;
	m_BoundNamedCombos[bPixel ? 1 : 0] = combo;
	entry = { m_hActiveSnapshotId, nDynamicIndex, m_nNamedResolveEpoch, pRecord, combo, m_NamedReferenceHints[bPixel ? 1 : 0], m_nNamedReferenceEpoch };
	return pRecord;
}

//-----------------------------------------------------------------------------
// Purpose: Draws a mesh through the bound material's shader (DrawMesh dispatch), or directly without a material
//-----------------------------------------------------------------------------
void CShaderAPIDX12::DrawMaterialMesh( CMeshDX12 *pMesh, int nFirstIndex, int nIndexCount, const CPrimList *pMore, int nMore )
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 MaterialDraw", DX12_DRAW_ZONES_ACTIVE );
	{
		ZoneNamedN( materialSync, "DX12 MaterialSyncMatrices", DX12_DRAW_ZONES_ACTIVE );
		if ( m_pShaderUtil )
			m_pShaderUtil->SyncMatrices();
	}
	{
		ZoneNamedN( materialTransforms, "DX12 MaterialTransforms", DX12_DRAW_ZONES_ACTIVE );
		CommitTransforms();
	}
	{
		ZoneNamedN( materialLighting, "DX12 MaterialLighting", DX12_DRAW_ZONES_ACTIVE );
		CommitVertexLighting();
	}
	if ( !pMesh || !m_pBoundMaterial )
	{
		DrawMesh( pMesh, nFirstIndex, nIndexCount );
		for ( int i = 0; i < nMore; ++i )
			DrawMesh( pMesh, pMore[i].m_FirstIndex, pMore[i].m_NumIndices );
		return;
	}
	if ( m_pShaderUtil && m_pShaderUtil->GetConfig().m_bSuppressRendering )
		return;
	CMeshDX12 *pPreviousMesh = m_pRenderMesh;
	const int nPreviousFirst = m_nRenderFirstIndex, nPreviousCount = m_nRenderIndexCount, nPreviousMore = m_nRenderMore;
	const CPrimList *pPreviousMore = m_pRenderMore;
	m_pRenderMesh = pMesh;
	m_nRenderFirstIndex = nFirstIndex;
	m_nRenderIndexCount = nIndexCount;
	m_pRenderMore = pMore;
	m_nRenderMore = nMore;
	// A mesh with a colour mesh is a static prop with baked vertex lighting: the engine set no lighting origin for it.
	if ( pMesh->ColorMesh() && m_pDevice )
		m_pDevice->Lighting().StaticPropLightingOrigin( uint64( reinterpret_cast<uintptr_t>( static_cast<IMesh *>( pMesh ) ) ), m_VsFloat[VERTEX_SHADER_MODEL], m_LightingOrigin );
	{
		ZoneNamedN( materialDispatch, "DX12 MaterialShaderDispatch", DX12_DRAW_ZONES_ACTIVE );
		const VertexCompressionType_t compression = CompressionType( pMesh->GetVertexFormat() );
		if ( m_pMaterialHost )
			m_pMaterialHost->DrawMaterial( m_pBoundMaterial, compression );
		else
			reinterpret_cast<IStockMaterialDrawDX12 *>( m_pBoundMaterial )->DrawMesh( compression );
	}
	m_pRenderMesh = pPreviousMesh;
	m_nRenderFirstIndex = nPreviousFirst;
	m_nRenderIndexCount = nPreviousCount;
	m_pRenderMore = pPreviousMore;
	m_nRenderMore = nPreviousMore;
}

//-----------------------------------------------------------------------------
// Purpose: Draws a mesh with its color and flex streams bound to slots 1 and 2
//-----------------------------------------------------------------------------
void CShaderAPIDX12::DrawMesh( CMeshDX12 *pMesh, int nFirstIndex, int nIndexCount )
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 DrawMesh", DX12_DRAW_ZONES_ACTIVE );
	if ( !pMesh )
		return;
	// Mesh draws use streams 0-2 only; slots 3-15 of the persistent array stay empty.
	VertexBindingDX12( &bindings )[16] = m_DrawMeshBindings;
	bindings[0] = { &pMesh->DrawVertices(), 0, 0, static_cast<uint32_t>( pMesh->DrawVertices().WrittenCount() ), 1, pMesh->GetVertexFormat() };
	const auto auxiliary = [&]( IMesh *pSource, int nOffset, unsigned nSlot ) -> bool
	{
		if ( !pSource )
		{
			bindings[nSlot] = {};
			return true;
		}
		CVertexBufferDX12 &vertices = static_cast<CMeshDX12 *>( pSource )->Vertices();
		const size_t nBytes = static_cast<size_t>( vertices.WrittenCount() ) * vertices.Stride();
		if ( nOffset < 0 || !vertices.Stride() || static_cast<size_t>( nOffset ) > nBytes )
			return false;
		bindings[nSlot] = { &vertices, static_cast<uint32_t>( nOffset ), 0, static_cast<uint32_t>( ( nBytes - nOffset ) / vertices.Stride() ), 1, vertices.GetVertexFormat() };
		return true;
	};
	if ( !auxiliary( pMesh->ColorMesh(), pMesh->ColorOffset(), 1 ) || !auxiliary( pMesh->FlexMesh(), pMesh->FlexOffset(), 2 ) )
		return;
	DrawBuffers( bindings, &pMesh->DrawIndices(), 0, pMesh->PrimitiveType(), nFirstIndex, nIndexCount, true, uint64(reinterpret_cast<uintptr_t>(static_cast<IMesh *>(pMesh))), pMesh );
}

//-----------------------------------------------------------------------------
// Purpose: Range check without division: first+count elements fit in n bytes iff (first+count)*size <= n.
//          Counts are bounded by the (<=UINT_MAX) byte extents before multiplying, so the products cannot overflow.
//-----------------------------------------------------------------------------
static inline bool RangeFitsDX12( uint64_t nFirst, uint64_t nCount, uint64_t nSize, uint64_t nAvailable )
{
	const uint64_t nEnd = nFirst + nCount;
	return nEnd <= nAvailable && nEnd * nSize <= nAvailable;
}

//-----------------------------------------------------------------------------
// Purpose: Reflects a record's native cbuffers and input signature once per active variant; null passes
//-----------------------------------------------------------------------------
static bool ReflectRecordInputsDX12( ShaderRecordDX12 *pRecord )
{
	if ( !pRecord )
		return true;
	if ( !ReflectNativeCBuffersDX12( pRecord ) )
		return false;
	if ( pRecord->inputSignatureReady )
		return true;
	const D3D12_SHADER_BYTECODE bytecode = pRecord->Bytecode();
	const bool bNative = pRecord->legacyBytecode.IsEmpty();
	if ( !ReadShaderInputSignatureDX12( bytecode.pShaderBytecode, bytecode.BytecodeLength, pRecord->inputSignature,
	         bNative ? &pRecord->nativeConstantRegisters : nullptr, bNative && !pRecord->stagePixel ? &pRecord->translated.outputLinkage : nullptr ) )
		return false;
	if ( bNative && !pRecord->stagePixel && !pRecord->stageGeometry )
	{
		// Native linkage metadata already lives in translated; cache flex ownership there too.
		// Classify once before publishing signature readiness, including private motion/shadow records.
		pRecord->translated.cpuFlexInput = false;
		for ( const ShaderInputElementDX12 &input : pRecord->inputSignature )
			if ( input.semanticIndex == 1 && !V_stricmp( input.semantic.Get(), "POSITION" ) )
			{
				pRecord->translated.cpuFlexInput = true;
				break;
			}
	}
	pRecord->inputSignatureReady = true;
	pRecord->linkageHashValid = false;
	pRecord->constantLayoutValid = false;
	return true;
}

// Prop replay fast path, verification (r_dx12_prop_replay_fast 2): what PrepareBindings and the draw read of a
// binding input, hashed by group. The prop constants are left out: every preparation uploads them again.
static void DigestReplayBinding( const CPipelineCacheDX12::BindingInputDX12 &input, const RecordedPipelineDX12 *pipeline, uint64_t ( &digest )[8] )
{
	const auto mix = []( uint64_t &hash, const void *data, size_t bytes )
	{
		const unsigned char *p = static_cast<const unsigned char *>( data );
		for ( size_t i = 0; i < bytes; ++i )
			hash = ( hash ^ p[i] ) * 1099511628211ull;
	};
	for ( uint64_t &hash : digest )
		hash = 14695981039346656037ull;
#define DIGEST( group, field ) mix( digest[group], &input.field, sizeof( input.field ) )
	DIGEST( 0, constantData ); DIGEST( 0, constantSizes ); DIGEST( 0, constantVersions ); DIGEST( 0, constantShaderIds ); DIGEST( 0, consumedRegisters );
	DIGEST( 1, nativeData ); DIGEST( 1, nativeSizes ); DIGEST( 1, nativeCopyBytes ); DIGEST( 1, nativeVersions ); DIGEST( 1, nativeStage ); DIGEST( 1, nativeCBufferMask );
	DIGEST( 2, rows ); DIGEST( 2, rowsOffset ); DIGEST( 2, rowsMask );
	DIGEST( 3, textures ); DIGEST( 3, srvSources ); DIGEST( 3, samplerIds ); DIGEST( 3, samplerTables.pixel.gpu.ptr ); DIGEST( 3, samplerTables.vertex.gpu.ptr );
	DIGEST( 4, propTriangles );
	DIGEST( 5, lightingAbi ); DIGEST( 5, lightingVisibilityRequired ); DIGEST( 5, lightingViewTable.gpu.ptr ); DIGEST( 5, lightingVisibilityTable.gpu.ptr );
	DIGEST( 5, lightingViewConstants ); DIGEST( 5, highresAbi ); DIGEST( 5, pbrSpotsTable.count ); DIGEST( 5, pbrSpotsTable.gpu.ptr );
	DIGEST( 6, probeAbi ); DIGEST( 6, probeTable.gpu.ptr ); DIGEST( 6, probeConstants );
	DIGEST( 6, screenSpaceTable.count ); DIGEST( 6, screenSpaceTable.gpu.ptr ); DIGEST( 6, screenSpaceView ); DIGEST( 6, volumetricConstants );
	DIGEST( 6, shadowSkyClipConstants ); DIGEST( 6, instanceTransforms ); DIGEST( 6, retireFence ); DIGEST( 6, vertexTextures ); DIGEST( 6, geometryStage );
#undef DIGEST
	mix( digest[7], &pipeline, sizeof( pipeline ) );
}

//-----------------------------------------------------------------------------
// Purpose: Validates the stream/index ranges, resolves translation, input layout, PSO, bindings and
//          constants for the current state and records one draw
void CShaderAPIDX12::DrawBuffers( const VertexBindingDX12 ( &bindings )[16], CIndexBufferDX12 *indices,
    size_t indexOffset, MaterialPrimitiveType_t primitive, int firstIndex, int indexCount, bool meshStreams, uint64 meshToken, const CMeshDX12 *mesh )
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 DrawBuffers", DX12_DRAW_ZONES_ACTIVE );
	m_ReplayRun.valid = false; // only a draw that completes below can be continued (ReplayRunDraw)
	if ( !m_pDevice || m_bDisallowAccess || !m_pDevice->CommandList() || !m_pDevice->NativeDevice() || !bindings[0].buffer || firstIndex < 0 || indexCount <= 0 )
		return;
	if ( !m_ActiveSnapshot.extraStagesValid )
		return;
	const ExtraShaderDX12 *geometryShader = m_ActiveSnapshot.geometryShader;
	const ExtraShaderDX12 *hullShader = m_ActiveSnapshot.hullShader;
	const ExtraShaderDX12 *domainShader = m_ActiveSnapshot.domainShader;
	const bool extraStages = geometryShader || hullShader;
	const bool shadowPass = m_pDevice->Lighting().ShadowPassActive();
	const bool depthPrepass = !shadowPass && m_bDepthPrepass;
	// Normal opaque submission also emits decals/overlays and ancillary model passes. They do not occlude the
	// color pass; admit only its actual opaque depth writers and leave all original vertex/raster state intact.
	if ( depthPrepass && ( m_ActiveSnapshot.translucent || !m_ActiveSnapshot.depthTest || !m_ActiveSnapshot.depthWrite ||
		m_ActiveSnapshot.polygonOffset == SHADER_POLYOFFSET_DECAL ||
		( m_pBoundMaterial && m_pBoundMaterial->GetMaterialVarFlag( MATERIAL_VAR_DECAL ) ) ) )
		return;
	// A relight pass has no caster, motion or depth-replay contribution: in a shadow pass it would lose its EQUAL test
	// and its cutout (it never alpha tests).
	if ( ( shadowPass || MotionPassActive() ) && AdditiveRelightSnapshot() )
		return;
	// The engine substitutes its own VS for the motion pass, which lacks the material's stage interfaces.
	if ( extraStages && !shadowPass && MotionPassActive() )
		return;
	if ( m_PropPrepass.capturing && ( depthPrepass || m_PropPrepass.captureColour ) )
		CapturePropPrepassDraw( bindings, indices, indexOffset, primitive, firstIndex, indexCount, meshStreams, meshToken, mesh );
	const bool opaqueCaster = shadowPass && !m_ActiveSnapshot.alphaTest;
	if ( shadowPass && !m_CasterEmit.active )
		LearnDepthWriteTemplate();
	const int nViewFlags = m_RenderingInts[INT_RENDERPARM_DX12_VIEW_FLAGS];
	const bool cheapAuxiliary = ( nViewFlags & DX12_VIEW_FLAG_REFLECTION ) != 0;
	// Auxiliary water views deliberately use the original BSP lightmap route.
	// Their native highres receiver would pay for the full baked/probe/shadow
	// path a second time and would not improve the reflection image.
	const bool highresMap = m_pDevice->Highres().EnhancedMap() && !cheapAuxiliary;
	if ( highresMap && m_pDevice->Highres().Rejected() )
		return;
	if ( m_bHighresNamedRoute != highresMap )
	{
		m_bHighresNamedRoute = highresMap;
		m_bNamedVertexShaderDirty = !m_ActiveSnapshot.vertexShaderName.empty();
		m_bNamedPixelShaderDirty = !m_ActiveSnapshot.pixelShaderName.empty();
		++m_nPipelineMemoEpoch;
	}
	const bool earlyDepthNamedRoute = highresMap && !shadowPass &&
		CanUseEarlyDepthDX12( m_ActiveSnapshot.alphaTest, m_ActiveSnapshot.alphaToCoverage, m_bAlphaToCoverage );
	if ( m_bEarlyDepthNamedRoute != earlyDepthNamedRoute )
	{
		m_bEarlyDepthNamedRoute = earlyDepthNamedRoute;
		m_bNamedPixelShaderDirty = !m_ActiveSnapshot.pixelShaderName.empty();
	}
	if ( !shadowPass && ( m_MotionPassState == MotionPassStateDX12::Suppressed || m_pDevice->Lighting().PresentationBlocked() ) )
		return;
	++m_nFrameDrawCount;
	++m_DrawStats.draws;
	if ( !m_CasterEmit.active ) // a batched shadow caster was counted when it was submitted, not when its batch is emitted
	{
		const int pass = shadowPass ? 0 : depthPrepass ? 1 : MotionPassActive() || m_ScreenSpace.contactReplay ? 4 : AdditiveRelightSnapshot() ? 3 : 2;
		++m_DrawStats.passDraws[pass];
		m_DrawStats.passTriangles[pass] += ( primitive == MATERIAL_TRIANGLES ? indexCount / 3 : primitive == MATERIAL_TRIANGLE_STRIP ? MAX( indexCount - 2, 0 ) : 0 ) * uint64_t( MAX( m_PropInstances.instances, 1u ) );
	}
	if ( shadowPass && !m_CasterEmit.active )
		++m_DrawStats.shadowDraws;
	const bool indexed = primitive != MATERIAL_POINTS;
	const size_t indexBytes = indices ? static_cast<size_t>( indices->WrittenCount() ) * indices->IndexSize() : 0;
	if ( indexed && ( !indices || indexOffset > indexBytes || ( indexOffset & ( indices->IndexSize() - 1 ) ) || indexBytes - indexOffset > UINT_MAX || !RangeFitsDX12( static_cast<uint32_t>( firstIndex ), static_cast<uint32_t>( indexCount ), indices->IndexSize(), indexBytes - indexOffset ) ) )
		return;
	for ( const VertexBindingDX12 &binding : bindings )
		if ( binding.buffer )
		{
			const size_t stride = binding.buffer->Stride(), bytes = static_cast<size_t>( binding.buffer->WrittenCount() ) * stride;
			if ( !stride || !binding.vertexCount || binding.byteOffset > bytes || bytes > UINT_MAX || !RangeFitsDX12( binding.firstVertex, binding.vertexCount, stride, bytes - binding.byteOffset ) )
				return;
		}
	if ( !indexed && ( static_cast<uint32_t>( firstIndex ) > bindings[0].firstVertex + bindings[0].vertexCount || static_cast<uint32_t>( indexCount ) > bindings[0].firstVertex + bindings[0].vertexCount - firstIndex ) )
		return;
	if ( m_Selection.Enabled() )
	{
		VMatrix modelView, modelToClip;
		MatrixMultiply( m_Matrices[MATERIAL_VIEW], m_Matrices[MATERIAL_MODEL], modelView );
		MatrixMultiply( m_Matrices[MATERIAL_PROJECTION], modelView, modelToClip );
		if ( indices )
			TestSelectionDX12( *bindings[0].buffer, *indices, primitive, firstIndex, indexCount, modelToClip,
			    m_ActiveSnapshot.culling && ( !m_bRasterOverride || m_RasterState.m_bCullEnable ), m_CullMode == MATERIAL_CULLMODE_CW, m_Selection, bindings[0].byteOffset, indexOffset );
		return;
	}
	{
		ZoneNamedN( drawCommit, "DX12 DrawCommit", DX12_DRAW_ZONES_ACTIVE );
		ProcessPendingTextureDeletes();
		CommitTransforms();
		CommitFogState();
		CommitVertexLighting();
	}
	if ( m_bNamedPixelShaderDirty )
	{
		ShaderRecordDX12 *record = ResolveActiveNamedShader( true, m_nPixelShaderIndex );
		m_hBoundPS = reinterpret_cast<PixelShaderHandle_t>( record );
		m_bBoundPixelShaderIsNamed = record != nullptr;
		m_bNamedPixelShaderDirty = false;
		if ( highresMap && !m_ActiveSnapshot.vertexShaderName.empty() )
			m_bNamedVertexShaderDirty = true;
	}
	// Batched-caster emission binds the instanced VS record directly; FlushShadowCasterBatch re-marks it dirty afterwards.
	if ( m_bNamedVertexShaderDirty && !m_CasterEmit.active )
	{
		ShaderRecordDX12 *record = ResolveActiveNamedShader( false, m_nVertexShaderIndex );
		m_hBoundVS = reinterpret_cast<VertexShaderHandle_t>( record );
		m_bBoundVertexShaderIsNamed = record != nullptr;
		m_bNamedVertexShaderDirty = false;
	}
	if ( highresMap && !shadowPass &&
		( ( !m_hBoundVS && !m_ActiveSnapshot.vertexShaderName.empty() ) ||
		  ( !m_hBoundPS && !m_ActiveSnapshot.pixelShaderName.empty() ) ) )
	{
		// A receiver that needs a highres variant was already rejected in ResolveActiveNamedShader. Anything else that
		// failed to resolve (decode failure, missing combo) loses only this draw, as on an ordinary map.
		static unsigned unresolved = 0;
		if ( unresolved++ < 32 )
			Warning( "ShaderAPIDX12: draw skipped, named shader unavailable vs=%s ps=%s material=%s\n", m_ActiveSnapshot.vertexShaderName.c_str(),
				m_ActiveSnapshot.pixelShaderName.c_str(), m_pBoundMaterial ? m_pBoundMaterial->GetName() : "<none>" );
		return;
	}
	if ( !shadowPass &&
		( ( !m_hBoundVS && V_strstr( m_ActiveSnapshot.vertexShaderName.c_str(), "_shadowmap_" ) ) ||
		  ( !m_hBoundPS && V_strstr( m_ActiveSnapshot.pixelShaderName.c_str(), "_shadowmap_" ) ) ) )
	{
		if ( highresMap ) m_pDevice->Highres().DisableMap( "native highres material shader unavailable" );
		else m_pDevice->Lighting().RejectUnsupportedLitShader( m_ActiveSnapshot.pixelShaderName.c_str() );
		return;
	}
	// Batched shadow casters: an opaque depthwrite draw of a static mesh inside an open caster batch is captured (its
	// cModel[0] rows, or the whole bone palette when skinned) and emitted later as one instanced draw per mesh range;
	// see FlushShadowCasterBatch.
	if ( m_CasterBatch.active && !m_CasterEmit.active && shadowPass && opaqueCaster && meshStreams && indexed &&
	    primitive == MATERIAL_TRIANGLES && m_hActiveSnapshotId >= 0 && !extraStages )
	{
		if ( m_hActiveSnapshotId != m_CasterBatch.lastSnapshot )
		{
			m_CasterBatch.lastSnapshot = m_hActiveSnapshotId;
			// Static index 0 = no colour depth, no tree sway; point fill would spawn a generated geometry stage.
			m_CasterBatch.lastSnapshotEligible = m_ActiveSnapshot.staticVertexIndex == 0 && m_ActiveSnapshot.polyFront == SHADER_POLYMODE_FILL &&
				!V_strcmp( m_ActiveSnapshot.vertexShaderName.c_str(), "depthwrite_vs51" );
		}
		// Dynamic index COMPRESSED_VERTS + 2*SKINNING + 4*MORPHING: no morph (zero flex stream). The record must be the
		// native VCS (a translated fallback reads DX9 register banks); no colour/flex stream; static buffers only (dynamic
		// ones are re-uploaded per content version); no explicit repetition.
		if ( m_CasterBatch.lastSnapshotEligible && ( m_nVertexShaderIndex & 4 ) == 0 &&
			m_bBoundVertexShaderIsNamed && m_hBoundVS != VERTEX_SHADER_HANDLE_INVALID && reinterpret_cast<ShaderRecordDX12 *>( m_hBoundVS )->legacyBytecode.IsEmpty() &&
			m_hBoundGS == GEOMETRY_SHADER_HANDLE_INVALID && !bindings[1].buffer && !bindings[2].buffer &&
			!bindings[0].buffer->IsDynamic() && !indices->IsDynamic() && bindings[0].repetitions == 1 )
		{
			CaptureShadowCaster( meshToken, mesh, bindings[0], indices, firstIndex, indexCount );
			++m_DrawStats.casterInstances;
			return;
		}
	}
	// A tagged caster (BeginShadowCasterCapture) with a draw the batch did not take cannot be replayed into other charts.
	if ( m_TaggedCasters.active && shadowPass && !m_CasterEmit.active )
		m_TaggedCasters.current.complete = false;
	VertexFormat_t format = bindings[0].format;
	const bool motionActive = !shadowPass && MotionPassActive();
	// A motion draw whose previous model/bone rows equal its current ones writes exactly the camera reprojection the
	// pass began with (same surface depth, same matrices): its history is recorded and the draw is dropped. Parked cars,
	// closed doors and resting physics props otherwise redraw every frame (c1m2: 0.8 ms for one truck).
	if ( motionActive && FillMotionBlock( bindings[0], indices, indexOffset, firstIndex, indexCount ) )
	{
		++m_DrawStats.motionStaticSkips;
		return;
	}
	const bool bDrawLodBiasEligible = m_bUpscalerLodBiasMaterialEligible && !shadowPass && !motionActive;
	if ( bDrawLodBiasEligible != m_bUpscalerLodBiasDrawEligible )
	{
		m_bUpscalerLodBiasDrawEligible = bDrawLodBiasEligible;
		++m_nTextureStateEpoch;
	}
	// non-depth-writing draws never contribute opaque depth; every replay draw is dropped while the private target
	// is unavailable so nothing is duplicated into the real scene.
	const bool contactReplay = !shadowPass && !motionActive && m_ScreenSpace.contactReplay;
	const bool skyboxDraw = m_bSkyboxPass && !shadowPass && !motionActive && !contactReplay;
	if ( contactReplay && ( !m_ContactDepth.replayDraws || m_ActiveSnapshot.translucent || !m_ActiveSnapshot.depthWrite ) )
		return;
	VertexLayoutDX12 explicitLayout;
	// Mesh layouts depend only on (format, stream flags); a small direct-mapped cache covers alternating formats.
	// The stream-2 declaration follows the flex mesh's own format (28-byte position/wrinkle/normal from GetFlexMesh).
	const bool flexWrinkle = bindings[2].buffer && ( bindings[2].format & VERTEX_WRINKLE );
	const uint8_t meshLayoutFlags = static_cast<uint8_t>( ( bindings[1].buffer ? 1 : 0 ) | ( bindings[2].buffer ? 2 : 0 ) | ( flexWrinkle ? 4 : 0 ) );
	SourceLayoutEntryDX12 &meshLayout = m_SourceLayouts[( static_cast<uint32_t>( format ) ^ static_cast<uint32_t>( format >> 29 ) ^ static_cast<uint32_t>( format >> 41 ) ^ meshLayoutFlags * 0x9E3779B1u ) % ARRAYSIZE( m_SourceLayouts )];
	VertexLayoutDX12 &sourceLayout = meshStreams ? meshLayout.layout : explicitLayout;
	{
		ZoneNamedN( sourceLayoutSetup, "DX12 SourceLayout", DX12_DRAW_ZONES_ACTIVE );
		if ( meshStreams )
		{
			if ( !meshLayout.valid || meshLayout.format != format || meshLayout.flags != meshLayoutFlags )
			{
				const VertexInputStreamsDX12 streams{ bindings[1].buffer != nullptr, bindings[2].buffer != nullptr, false, flexWrinkle };
				sourceLayout = ComputeVertexLayoutDX12( format, nullptr, nullptr, streams );
				meshLayout.format = format;
				meshLayout.flags = meshLayoutFlags;
				meshLayout.translationKey = sourceLayout.valid ? TranslationLayoutKey( sourceLayout ) : 0;
				meshLayout.valid = true;
			}
			m_nSourceLayoutTranslationKey = meshLayout.translationKey;
		}
		else
		{
			sourceLayout = {};
			sourceLayout.valid = true;
			sourceLayout.stride = bindings[0].buffer->Stride();
			for ( unsigned slot = 0; slot < ARRAYSIZE( bindings ); ++slot )
				if ( bindings[slot].buffer )
				{
					const VertexLayoutDX12 &physical = bindings[slot].buffer->Layout();
					VertexLayoutDX12 subset;
					const VertexLayoutDX12 *usage = &physical;
					if ( bindings[slot].format != bindings[slot].buffer->GetVertexFormat() )
					{
						subset = ComputeVertexLayoutDX12( bindings[slot].format );
						usage = &subset;
					}
					if ( !physical.valid || !usage->valid )
						return;
					format |= bindings[slot].format;
					for ( uint32_t i = 0; i < usage->inputCount; ++i )
					{
						const VertexInputDX12 *element = nullptr;
						for ( uint32_t j = 0; j < physical.inputCount; ++j )
							if ( usage->inputs[i].semanticIndex == physical.inputs[j].semanticIndex && !V_strcmp( usage->inputs[i].semantic, physical.inputs[j].semantic ) )
							{
								element = &physical.inputs[j];
								break;
							}
						if ( !element || sourceLayout.inputCount == MAX_VERTEX_INPUTS_DX12 )
							return;
						for ( uint32_t j = 0; j < sourceLayout.inputCount; ++j )
							if ( sourceLayout.inputs[j].semanticIndex == element->semanticIndex && !V_strcmp( sourceLayout.inputs[j].semantic, element->semantic ) )
							{
								Warning( "ShaderAPIDX12: duplicate explicit vertex semantic %s%u\n", element->semantic, element->semanticIndex );
								return;
							}
						sourceLayout.inputs[sourceLayout.inputCount] = *element;
						sourceLayout.inputs[sourceLayout.inputCount++].inputSlot = slot;
					}
				}
		}
	}
	if ( !sourceLayout.valid )
		return;
	ShaderRecordDX12 *vsRecord = motionActive ? MotionVertexShader( format ) : ( m_hBoundVS == VERTEX_SHADER_HANDLE_INVALID ? nullptr : reinterpret_cast<ShaderRecordDX12 *>( m_hBoundVS ) );
	ShaderRecordDX12 *psRecord = opaqueCaster ? nullptr : motionActive ? m_pMotionPS : ( m_hBoundPS == PIXEL_SHADER_HANDLE_INVALID ? nullptr : reinterpret_cast<ShaderRecordDX12 *>( m_hBoundPS ) );
	const bool modelPixelShader = psRecord && !V_strcmp( m_ActiveSnapshot.pixelShaderName.c_str(), "pbr_model_ps51" );
	// Coverage that depends on the pixel shader: the alpha test, A2C, and the INFECTED wound cutout clip().
	const bool coverageKill = m_ActiveSnapshot.alphaTest || m_ActiveSnapshot.alphaToCoverage || m_bAlphaToCoverage ||
		( modelPixelShader && ( m_ActiveSnapshot.staticPixelIndex / kModelInfectedStride ) % 2 == 1 );
	// After the main view's depth prepass, a cutout opaque depth writer into the scene depth already has its exact
	// visible depth (same VS, same coverage expression). The color pass tests it EQUAL and read-only: fragments in front
	// of a farther surface seen through this draw's own cutout holes fail before shading. A discard with depth writes on
	// would force a late depth test, so pbr_model_ps51 is bound in its ALPHATEST=0 combo (kill compiled away): under
	// EQUAL the prepass already decided coverage. The wound clip stays, but with depth writes off it no longer blocks
	// early depth. Fixed-coverage opaque draws keep early depth as they are and are left alone.
	const bool prepassReadOnly = m_bDepthPrepassResolved && !depthPrepass && !shadowPass && !motionActive && !contactReplay &&
		!skyboxDraw && !m_bSkyboxPass && !m_ActiveSnapshot.translucent && m_ActiveSnapshot.depthTest && m_ActiveSnapshot.depthWrite &&
		coverageKill && m_RenderTargets[0] == SHADER_RENDERTARGET_BACKBUFFER && m_hDepthTarget == SHADER_RENDERTARGET_DEPTHBUFFER;
	if ( prepassReadOnly )
	{
		++m_DrawStats.prepassReadOnlyDraws;
		if ( modelPixelShader && ( m_ActiveSnapshot.staticPixelIndex / kModelAlphaTestStride ) % 2 == 1 )
		{
			ShaderRecordDX12 *noKill = ResolveNamedShader( "pbr_model_ps51", true, m_ActiveSnapshot.staticPixelIndex - kModelAlphaTestStride, m_nPixelShaderIndex );
			if ( noKill && noKill->legacyBytecode.IsEmpty() )
			{
				psRecord = noKill;
				m_BoundNamedCombos[1] = m_NamedShaderCombos[m_NamedComboHints[1]];
				// The bound PS handle still names the ordinary combo: the next draw re-resolves it.
				m_bNamedPixelShaderDirty = true;
			}
		}
	}
	if ( depthPrepass && coverageKill )
	{
		// Select coverage only AFTER resolving the ordinary VS: pixel metadata must not change its highres
		// routing or vertex program. These twins compile the exact original alpha expression and combo ABI.
		const char *logical = m_ActiveSnapshot.pixelShaderName.c_str();
		const char *coverage = !V_strcmp( logical, "pbr_model_ps51" ) ? "pbr_model_depthprepass_ps51" :
			( !V_strcmp( logical, "pbr_world_ps51" ) || !V_strcmp( logical, "pbr_world_highres_ps51" ) ) ? "pbr_world_depthprepass_ps51" : nullptr;
		if ( coverage )
		{
			psRecord = ResolveNamedShader( coverage, true, m_ActiveSnapshot.staticPixelIndex, m_nPixelShaderIndex );
			if ( !psRecord || !psRecord->legacyBytecode.IsEmpty() )
			{
				if ( highresMap ) m_pDevice->Highres().DisableMap( "native depth-prepass coverage shader unavailable" );
				return;
			}
			m_BoundNamedCombos[1] = m_NamedShaderCombos[m_NamedComboHints[1]];
		}
	}
	if ( ( vsRecord && !ReflectNativeCBuffersDX12( vsRecord ) ) || ( psRecord && !ReflectNativeCBuffersDX12( psRecord ) ) )
	{
		if ( highresMap ) m_pDevice->Highres().DisableMap( "highres native shader reflection failed" );
		return;
	}
	const auto samplerMask = [&]( const ShaderRecordDX12 *record, uint32_t all )
	{
		if ( m_hBoundGS != GEOMETRY_SHADER_HANDLE_INVALID || !record ) return all;
		if ( record->legacyBytecode.IsEmpty() ) return record->nativeSamplerMask & all;
		return record->activeVariantValid ? record->translated.usedSamplerMask & all : all;
	};
	const bool prepassNullPS = depthPrepass && !m_ActiveSnapshot.alphaTest &&
		!m_ActiveSnapshot.alphaToCoverage && !m_bAlphaToCoverage && !m_nClipPlaneMask &&
		m_HeightClipMode == MATERIAL_HEIGHTCLIPMODE_DISABLE && !m_bFastClipEnabled &&
		( !psRecord || psRecord->forceEarlyDepth );
	const uint32_t pixelSamplers = opaqueCaster || ( prepassNullPS && m_hBoundGS == GEOMETRY_SHADER_HANDLE_INVALID ) ?
		0u : samplerMask( psRecord, 0xffff ), vertexSamplers = samplerMask( vsRecord, 0xf );
	const uint32_t sampledMask = pixelSamplers | ( vertexSamplers << 16 );
	// Only the native PBR model environment pass owns these two extra SRVs. Keep the existing
	// engine binding as fallback, and do not mutate the material system's current texture state.
	constexpr unsigned kCubeSlots[] = { 2, 14, 15 };
	constexpr uint32_t kCubeMask = ( 1u << 2 ) | ( 1u << 14 ) | ( 1u << 15 );
	const bool modelCubeBlend = modelPixelShader && psRecord->legacyBytecode.IsEmpty() && ( pixelSamplers & kCubeMask ) == kCubeMask;
	NativeCBufferSlotDX12 &modelMaterial = m_NativePSBlocks[0];
	unsigned char *cubeWeightData = nullptr;
	if ( modelCubeBlend && m_PsFloat[9][3] != 0.0f )
		for ( const auto &block : psRecord->nativeCBuffers )
		{
			if ( block.name != "PBRMaterialPS" || block.registerSpace != 1 || block.shaderRegister != 1 ||
			     !modelMaterial.written || modelMaterial.layoutHash != block.layoutHash )
				continue;
			for ( const auto &member : block.members )
				if ( member.name == "g_EnvmapOrigin" && member.byteSize == 4 * sizeof( float ) &&
				     size_t( member.offset ) + member.byteSize <= modelMaterial.byteSize )
				{
					cubeWeightData = modelMaterial.bytes.Base() + member.offset;
					break;
				}
			break;
		}
	ShaderAPITextureHandle_t blendedTextures[ARRAYSIZE( m_BoundTextures )];
	const ShaderAPITextureHandle_t *drawPixelTextures = m_BoundTextures;
	float cubemapWeights[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
	// Kept for ReplayRunDraw: the cubemaps selected for this draw's lighting origin.
	ShaderAPITextureHandle_t cubeOriginal = 0, cubeHandles[3]{};
	bool cubeSelect = false, cubeViewModel = false;
	if ( modelCubeBlend )
	{
		const ShaderAPITextureHandle_t original = m_PsFloat[4][0] != 0.0f ? m_BoundTextures[2] : 0;
		ShaderAPITextureHandle_t handles[3] = { original, original, original };
		if ( original && cubeWeightData && !shadowPass && !contactReplay && !depthPrepass && !skyboxDraw )
		{
			// The studio lighting origin can be stale on viewmodels. Use the current camera in
			// the same viewport-depth bracket the renderer uses for its viewmodel passes.
			const bool viewModel = m_nViewportCount > 0 && m_Viewports[0].m_flMaxZ <= 0.1f;
			if ( !viewModel || m_bCachedCameraValid )
				SelectMapCubemaps( original, viewModel ? m_CameraPosition : m_LightingOrigin, handles, cubemapWeights );
			cubeSelect = true;
			cubeViewModel = viewModel;
		}
		cubeOriginal = original;
		memcpy( cubeHandles, handles, sizeof( cubeHandles ) );
		memcpy( blendedTextures, m_BoundTextures, sizeof( blendedTextures ) );
		for ( unsigned i = 0; i < ARRAYSIZE( kCubeSlots ); ++i )
			blendedTextures[kCubeSlots[i]] = handles[i];
		drawPixelTextures = blendedTextures;
	}
	if ( m_nPreparedSamplerMask != sampledMask )
	{
		m_PreparedSamplerTables = {};
		m_nPreparedSamplerMask = sampledMask;
	}
	// Resolve the scalar companion before ordinary texture-set reuse. CPU data is read
	// through const spans, with the same semantic streams and physical addressing as IA.
	SunReceiverCoordinatesDX12 sunCoordinates{};
	// The same actual CPU geometry descriptor feeds world proof and prop topology.
	SunReceiverDrawDX12 sunDraw;
	sunDraw.indices = indices;
	sunDraw.layout = &sourceLayout;
	sunDraw.pixelShader = !shadowPass && psRecord && psRecord->lightingAbi ? psRecord : nullptr;
	sunDraw.vertexLogical = m_ActiveSnapshot.vertexShaderName.c_str();
	sunDraw.pixelLogical = m_ActiveSnapshot.pixelShaderName.c_str();
	sunDraw.indexOffset = indexOffset;
	sunDraw.primitive = primitive;
	sunDraw.firstIndex = firstIndex;
	sunDraw.indexCount = indexCount;
	sunDraw.materialToken = uint64(reinterpret_cast<uintptr_t>(m_pBoundMaterial));
	sunDraw.materialName = m_pBoundMaterial ? m_pBoundMaterial->GetName() : nullptr;
	sunDraw.pass = uint32(m_hActiveSnapshotId);
	sunDraw.diagnosticFlags = (m_ActiveSnapshot.translucent ? DX12_PROP_DRAW_TRANSLUCENT : 0u) |
		(m_ActiveSnapshot.alphaTest ? DX12_PROP_DRAW_ALPHA_TEST : 0u);
	if ( mesh )
		sunDraw.diagnosticFlags |= DX12_PROP_DRAW_AUXILIARY_KNOWN |
			(mesh->ColorMesh() ? DX12_PROP_DRAW_COLOR_PRESENT : 0u) |
			(mesh->FlexMesh() ? DX12_PROP_DRAW_FLEX_PRESENT : 0u) |
			(mesh->IsDynamic() ? DX12_PROP_DRAW_DYNAMIC_MESH : 0u);
	for ( unsigned slot = 0; slot < ARRAYSIZE( bindings ); ++slot )
	{
		sunDraw.streams[slot].buffer = bindings[slot].buffer;
		sunDraw.streams[slot].byteOffset = bindings[slot].byteOffset;
		sunDraw.streams[slot].firstVertex = bindings[slot].firstVertex;
		sunDraw.streams[slot].vertexCount = bindings[slot].vertexCount;
		sunDraw.streams[slot].repetitions = bindings[slot].repetitions;
	}
	if ( !highresMap )
	{
	if ( !m_pDevice->Lighting().ResolveSunReceiverDraw( sunDraw, sunCoordinates ) )
		return;
	}
	const bool sunCoordinateInput = sunCoordinates.count != 0;
	size_t sunCoordinateBytes = 0;
	if ( sunCoordinateInput )
	{
		// Upload a prefix indexed by the original IB values, never by a rebased firstVertex.
		const auto rejectCoordinates = [&]()
		{
			m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_SHADER_UNAVAILABLE );
		};
		if ( !sunCoordinates.values || sunCoordinates.count > UINT_MAX / ( 2 * sizeof( float ) ) )
		{
			rejectCoordinates();
			return;
		}
		sunCoordinateBytes = size_t( sunCoordinates.count ) * 2 * sizeof( float );
		if ( indexed )
		{
			const CIndexBufferDX12 &sourceIndices = *indices;
			const auto data = sourceIndices.Data();
			const uint32_t indexSize = sourceIndices.IndexSize();
			if ( ( indexSize != 2 && indexSize != 4 ) || indexOffset > data.size() ||
			     uint64_t( firstIndex ) + uint32_t( indexCount ) > ( data.size() - indexOffset ) / indexSize )
			{
				rejectCoordinates();
				return;
			}
			const unsigned char *source = data.data() + indexOffset + size_t( firstIndex ) * indexSize;
			const uint64_t vertexEnd = uint64_t( bindings[0].firstVertex ) + bindings[0].vertexCount;
			for ( int i = 0; i < indexCount; ++i, source += indexSize )
			{
				uint32_t vertex = 0;
				if ( indexSize == 2 )
				{
					uint16_t value;
					memcpy( &value, source, sizeof( value ) );
					vertex = value;
				}
				else
					memcpy( &vertex, source, sizeof( vertex ) );
				if ( vertex >= sunCoordinates.count || vertex < bindings[0].firstVertex || vertex >= vertexEnd )
				{
					rejectCoordinates();
					return;
				}
			}
		}
		else if ( uint32_t( firstIndex ) < bindings[0].firstVertex || uint64_t( firstIndex ) + uint32_t( indexCount ) > sunCoordinates.count )
		{
			rejectCoordinates();
			return;
		}
	}
	// Persistent binding input: only slots sampled by the previous draw but not this one need resetting.
	CPipelineCacheDX12::BindingInputDX12 &bindingInput = m_DrawBindingInput;
	if ( m_DrawBindingNull.ptr != m_Pipeline.NullShaderResourceView().ptr )
	{
		bindingInput = CPipelineCacheDX12::BindingInputDX12( m_Pipeline.NullShaderResourceView() );
		for ( size_t i = 0; i < ARRAYSIZE( bindingInput.samplerDescs ); ++i )
			bindingInput.samplerDescs[i] = CPipelineCacheDX12::DefaultSamplerDesc();
		m_DrawBindingNull = m_Pipeline.NullShaderResourceView();
		m_nDrawBindingMask = 0;
	}
	const auto clearSlot = [&]( size_t slot )
	{
		bindingInput.textures[slot] = nullptr;
		bindingInput.srvSources[slot] = m_DrawBindingNull;
		bindingInput.samplerDescs[slot] = CPipelineCacheDX12::DefaultSamplerDesc();
		bindingInput.samplerIds[slot] = 0;
	};
	for ( uint32_t stale = m_nDrawBindingMask & ~sampledMask; stale; stale &= stale - 1 )
	{
		unsigned long bit = 0;
		_BitScanForward( &bit, stale );
		clearSlot( bit );
	}
	m_nDrawBindingMask = sampledMask;
	// Every constant bank field is assigned below: shader banks by the constants lambda, extension banks after it.
	// Reserve a complete sampler table before recording any transient GPU addresses.
	// A flush after geometry/constant uploads could recycle addresses in this draw.
	const auto prepareTextures = [&]
	{
		ZoneNamedN( ___tracy_scoped_zone, "DX12 PrepareTextures", DX12_DRAW_ZONES_ACTIVE );
		const auto prepareSlot = [&]( size_t slot, ShaderAPITextureHandle_t handle, bool srgb, bool comparison )
		{
			PreparedTextureSlot &cached = m_PreparedTextureSlots[slot];
			// No texture changed sampled state, sampler parameters, resource or lifetime since this slot was prepared.
			if ( cached.valid && cached.handle == handle && cached.srgb == srgb && cached.comparison == comparison && cached.epoch == m_nTextureStateEpoch )
			{
				bindingInput.textures[slot] = cached.resource;
				bindingInput.samplerDescs[slot] = cached.sampler;
				bindingInput.samplerIds[slot] = cached.samplerId;
				bindingInput.srvSources[slot] = cached.source;
				if ( !cached.source.ptr )
					bindingInput.srvDescs[slot] = cached.srv;
				return;
			}
			TextureRecord *record = cached.valid && cached.record && cached.handle == handle ? cached.record : ( handle > 0 ? FindTexture( handle ) : nullptr );
			const bool reusable = cached.valid && cached.handle == handle && cached.record == record && cached.srgb == srgb && cached.comparison == comparison &&
			    cached.epoch == m_nTextureStateEpoch && ( !record || ( record->sampledStateValid && record->resource.Get() == cached.resource ) );
			if ( !reusable )
			{
				ID3D12Resource *resource = nullptr;
				D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
				D3D12_SAMPLER_DESC sampler{};
				D3D12_CPU_DESCRIPTOR_HANDLE source{};
				if ( !PrepareSampledTexture( handle, srgb, &resource, srv, sampler, &source, comparison ) )
				{
					cached.valid = false;
					m_PreparedSamplerTables = {};
					clearSlot( slot );
					return;
				}
				if ( sampler.AddressU == 0 )
					sampler = CPipelineCacheDX12::DefaultSamplerDesc();
				// Interned ids are process-stable, so an unchanged description keeps its id without a lookup.
				if ( !cached.valid || memcmp( &cached.sampler, &sampler, sizeof( sampler ) ) )
				{
					m_PreparedSamplerTables = {};
					cached.samplerId = m_Pipeline.InternSampler( sampler );
				}
				cached.handle = handle;
				cached.record = record;
				cached.resource = resource;
				cached.srv = srv;
				cached.sampler = sampler;
				cached.source = source;
				cached.srgb = srgb;
				cached.comparison = comparison;
				cached.valid = true;
			}
			cached.epoch = m_nTextureStateEpoch;
			bindingInput.textures[slot] = cached.resource;
			bindingInput.samplerDescs[slot] = cached.sampler;
			bindingInput.samplerIds[slot] = cached.samplerId;
			bindingInput.srvSources[slot] = cached.source;
			if ( !cached.source.ptr )
				bindingInput.srvDescs[slot] = cached.srv;
		};
		for ( size_t i = 0; i < ARRAYSIZE( m_BoundTextures ); ++i )
			if ( pixelSamplers & ( 1u << i ) )
				prepareSlot( i, drawPixelTextures[i], ( m_ActiveSnapshot.srgbReadMask & ( 1u << i ) ) != 0, ( m_ActiveSnapshot.comparisonSamplerMask & ( 1u << i ) ) != 0 );
		if ( modelCubeBlend && m_PsFloat[4][0] != 0.0f &&
		     ( !bindingInput.textures[2] || ( cubemapWeights[1] > 0.0f && !bindingInput.textures[14] ) ||
		       ( cubemapWeights[2] > 0.0f && !bindingInput.textures[15] ) ) )
		{
			const auto original = m_BoundTextures[2];
			const bool srgb = ( m_ActiveSnapshot.srgbReadMask & ( 1u << 2 ) ) != 0;
			for ( unsigned slot : kCubeSlots )
			{
				blendedTextures[slot] = original;
				prepareSlot( slot, original, srgb, false );
			}
			cubemapWeights[0] = 1.0f;
			cubemapWeights[1] = cubemapWeights[2] = 0.0f;
		}
		for ( size_t i = 0; i < ARRAYSIZE( m_VertexTextures ); ++i )
			if ( vertexSamplers & ( 1u << i ) )
				prepareSlot( 16 + i, m_VertexTextures[i], false, false );
	};
	// Whole-set reuse: identical bound textures, sampled masks and texture state since the previous draw in this
	// recording mean every slot would take its prepared fast path and the sampler table is still reserved.
	// Field-wise compare against the previous prepared set; the key is written only when the set is re-prepared.
	const uint64_t textureFence = m_pDevice->NextFenceValue();
	const TextureSetKeyDX12 &lastSet = m_LastTextureSet;
	bool textureSetReused = m_bTextureSetValid && m_PreparedSamplerTables.Valid() && m_nPreparedSamplerFence == textureFence && lastSet.fence == textureFence && lastSet.epoch == m_nTextureStateEpoch &&
	    lastSet.sampledMask == sampledMask && lastSet.srgbMask == m_ActiveSnapshot.srgbReadMask && lastSet.comparisonMask == m_ActiveSnapshot.comparisonSamplerMask && lastSet.nullView == m_DrawBindingNull.ptr &&
	    !memcmp( lastSet.pixel, drawPixelTextures, sizeof( lastSet.pixel ) ) && !memcmp( lastSet.vertex, m_VertexTextures, sizeof( m_VertexTextures ) );
	if ( !textureSetReused )
		prepareTextures();
	bindingInput.texturesUnchanged = textureSetReused;
	// Completed-fence reclamation runs at submission/frame boundaries; a failed sampler reservation
	// first retries after reclaiming, and only then forces a GPU wait.
	bindingInput.samplerTables = m_PreparedSamplerTables.Valid() && m_nPreparedSamplerFence == m_pDevice->NextFenceValue() ? m_PreparedSamplerTables : m_Pipeline.PrepareSamplerTables( bindingInput.samplerDescs, bindingInput.samplerIds, m_pDevice->NextFenceValue() );
	if ( !bindingInput.samplerTables.Valid() )
	{
		m_Pipeline.Reclaim( m_pDevice->CompletedFenceValue() );
		bindingInput.samplerTables = m_Pipeline.PrepareSamplerTables( bindingInput.samplerDescs, bindingInput.samplerIds, m_pDevice->NextFenceValue() );
	}
	if ( !bindingInput.samplerTables.Valid() )
	{
		// Sampler exhaustion is fence pressure, not a permanent lighting failure. The
		// active view/pass and resolved carrier are CPU-owned across Submit; their
		// descriptors, uploads and target bindings are prepared below for the new fence.
		++m_DrawStats.samplerStalls;
		if ( !m_pDevice->Submit( true ) )
			return;
		m_Pipeline.InvalidateGraphicsBindings();
		textureSetReused = false;
		bindingInput.texturesUnchanged = false;
		m_Pipeline.Reclaim( m_pDevice->CompletedFenceValue() );
		prepareTextures();
		bindingInput.samplerTables = m_Pipeline.PrepareSamplerTables( bindingInput.samplerDescs, bindingInput.samplerIds, m_pDevice->NextFenceValue() );
		if ( !bindingInput.samplerTables.Valid() )
		{
			if ( shadowPass || m_pDevice->Lighting().ReceiverFeatureGeneration() )
				m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_RESIDENCY );
			Warning( "ShaderAPIDX12: sampler descriptors unavailable after completion\n" );
			return;
		}
	}
	// Reuse only within this recording fence: the cache reservation already protects its lifetime.
	m_PreparedSamplerTables = bindingInput.samplerTables;
	m_nPreparedSamplerFence = m_pDevice->NextFenceValue();
	// Recompute the key: the retry path may have submitted (new fence) and re-prepared slots.
	if ( !textureSetReused )
	{
		TextureSetKeyDX12 &key = m_LastTextureSet;
		memcpy( key.pixel, drawPixelTextures, sizeof( key.pixel ) );
		memcpy( key.vertex, m_VertexTextures, sizeof( key.vertex ) );
		key.sampledMask = sampledMask;
		key.srgbMask = m_ActiveSnapshot.srgbReadMask;
		key.comparisonMask = m_ActiveSnapshot.comparisonSamplerMask;
		key.nullView = m_DrawBindingNull.ptr;
	}
	m_LastTextureSet.fence = m_pDevice->NextFenceValue();
	m_LastTextureSet.epoch = m_nTextureStateEpoch;
	m_bTextureSetValid = true;
	// Update only the xyz of the reflected cbuffer member. Its w is the local-probe mode flag;
	// explicitly authored boxes keep the original capture origin and never enter this path.
	constexpr size_t kCubeWeightBytes = ARRAYSIZE( kCubeSlots ) * sizeof( float );
	if ( cubeWeightData && memcmp( cubeWeightData, cubemapWeights, kCubeWeightBytes ) )
	{
		memcpy( cubeWeightData, cubemapWeights, kCubeWeightBytes );
		modelMaterial.version = ++m_nNativePSVersion;
	}
	bindingInput.retireFence = m_pDevice->NextFenceValue();
	const uint64_t retireFence = bindingInput.retireFence;
	CCommandRecorderDX12 *list = m_pDevice->CommandList();
	bool pipelineBound = false, pipelineCreationFailed = false;
	RenderTargetBindingDX12 target; // PrepareRenderTargets assigns it before any use
	bool gbufferTargets = false, ssrPayloadTargets = false;
	{
		ZoneNamedN( drawTargets, "DX12 DrawTargets", DX12_DRAW_ZONES_ACTIVE );
		if ( !( shadowPass ? m_pDevice->Lighting().PrepareShadowDraw( target, m_PrivateShadowViewport, m_PrivateShadowScissor ) : motionActive ? PrepareMotionBinding( target ) : PrepareRenderTargets( target ) ) || ( !target.colorCount && !target.depth ) )
		{
			static unsigned invalidTarget = 0;
			if ( invalidTarget++ < 6 )
				Warning( "ShaderAPIDX12: draw target unavailable colorCount=%u depth=%p\n", target.colorCount, target.depth );
			return;
		}
		if ( depthPrepass && ( target.depth != m_pDevice->SceneDepth() || m_RenderTargets[0] != SHADER_RENDERTARGET_BACKBUFFER ) )
			return;
		// Contact replay: the scene depth is replaced by the private copy (same shape); RTV0 stays bound only so the
		// raster/A2C configuration matches the ordinary draw, with every colour write masked off in the PSO.
		if ( contactReplay )
		{
			if ( target.depth != m_pDevice->SceneDepth() || target.colorCount != 1 || !m_ContactDepth.resource ||
			     target.sampleCount != static_cast<int>( m_ContactDepth.samples ) || target.sampleQuality != static_cast<int>( m_ContactDepth.quality ) ||
			     target.width != static_cast<int>( m_ContactDepth.width ) || target.height != static_cast<int>( m_ContactDepth.height ) )
				return;
			target.depth = m_ContactDepth.resource.Get();
			target.dsv = m_ContactDepth.dsv;
			TransitionContactDepth( D3D12_RESOURCE_STATE_DEPTH_WRITE );
			target.depthFormat = m_pDevice->SceneDepthFormat();
		}
		// PBR G-buffer: only an opaque main-view draw whose native PS declares eight SV_Targets gets the extra targets;
		// every other draw (and every PSO) keeps its single render target. Legacy draws never write them (see gbuffer_dx12.cpp).
		// Targets 3/4/5 (environment + specular distance, SSR response, direct specular; plus 6, the distance, when the
		// payload is R11G11B10) attach only while the bracket captures SSR; the contact-depth replay binds no G-buffer
		// target at all. Unbound PS outputs are discarded. The additive realtime pass of the two-pass PBR lighting owns
		// the payload's direct specular (its baked pass gathers none): it attaches the payload targets while SSR
		// captures, and its PSO writes only S and D (relightPayload).
		const bool relightPayload = AdditiveRelightSnapshot() && m_ScreenSpace.ssrCapture && m_pGBufferEnvironment;
		if ( m_bGBufferPass && psRecord && psRecord->gbuffer && !shadowPass && !motionActive && !m_ScreenSpace.contactReplay && !depthPrepass && target.colorCount == 1 &&
		     m_RenderTargets[0] == SHADER_RENDERTARGET_BACKBUFFER && ( !m_ActiveSnapshot.translucent || relightPayload ) )
		{
			const bool ssrPayload = m_ScreenSpace.ssrCapture && m_pGBufferEnvironment;
			const int gbufferCount = static_cast<int>( ssrPayload ? GBufferPayloadTargets() : kGBufferBaseTargets );
			for ( int i = 0; i < gbufferCount; ++i )
			{
				target.colors[1 + i] = GBufferTarget( i );
				target.rtvs[1 + i] = m_GBufferRtv[i];
				target.colorFormats[1 + i] = GBufferFormat( i );
			}
			target.colorCount = 1 + gbufferCount;
			// The split additive relight owns only SSR specular/distance, never material colour.
			if ( m_pGBufferAlbedo && !relightPayload )
			{
				for ( UINT i = target.colorCount; i <= kGBufferAlbedoTarget; ++i )
				{
					target.rtvs[i] = m_GBufferNullRtv;
					target.colors[i] = nullptr;
					// The descriptor is typed, but no resource backs this output slot.
					target.colorFormats[i] = DXGI_FORMAT_UNKNOWN;
				}
				target.rtvs[7] = m_GBufferRtv[kGBufferAlbedoTarget];
				target.colors[7] = m_pGBufferAlbedo.Get();
				target.colorFormats[7] = GBufferFormat( kGBufferAlbedoTarget );
				target.colorCount = 8;
			}
			const uint32 mask = ( ( 1u << gbufferCount ) - 1 ) |
				( target.colorCount == 8 ? 1u << kGBufferAlbedoTarget : 0 );
			TransitionGBufferTargets( mask, D3D12_RESOURCE_STATE_RENDER_TARGET );
			gbufferTargets = true;
			ssrPayloadTargets = ssrPayload;
		}
		// Start a new list only at a real scene draw. Rebind every native
		// graphics argument and never split a native occlusion query.
		if ( !shadowPass && !motionActive && !contactReplay && m_ActiveOcclusionQueries.IsEmpty() &&
			m_pDevice->BeginSceneDrawList() )
		{
			m_Pipeline.BeginNativeCapture();
			m_Pipeline.InvalidateGraphicsBindings();
		}
		m_Pipeline.BindRenderTargets( list, target.colorCount, target.rtvs, target.colors, target.depth ? &target.dsv : nullptr, target.depth, retireFence );
	}
	D3D12_VIEWPORT viewport{ 0, 0, static_cast<float>( target.width ), static_cast<float>( target.height ), 0, 1 };
	if ( m_nViewportCount > 0 )
	{
		const ShaderViewport_t &v = m_Viewports[0];
		viewport.TopLeftX = static_cast<float>( v.m_nTopLeftX );
		viewport.TopLeftY = static_cast<float>( v.m_nTopLeftY );
		viewport.Width = static_cast<float>( MAX( 0, v.m_nWidth ) );
		viewport.Height = static_cast<float>( MAX( 0, v.m_nHeight ) );
		viewport.MinDepth = v.m_flMinZ;
		viewport.MaxDepth = v.m_flMaxZ;
	}
	D3D12_RECT scissor{ 0, 0, target.width, target.height };
	if ( m_FastIntParams[4] )
	{
		scissor.left = MAX( 0L, static_cast<LONG>( m_FastIntParams[0] ) );
		scissor.top = MAX( 0L, static_cast<LONG>( m_FastIntParams[1] ) );
		scissor.right = MAX( scissor.left, MIN( static_cast<LONG>( target.width ), static_cast<LONG>( m_FastIntParams[2] ) ) );
		scissor.bottom = MAX( scissor.top, MIN( static_cast<LONG>( target.height ), static_cast<LONG>( m_FastIntParams[3] ) ) );
	}
	if ( shadowPass )
	{
		viewport = m_PrivateShadowViewport;
		scissor = m_PrivateShadowScissor;
	}
	m_Pipeline.BindDrawState( list, viewport, scissor, retireFence );
	float drawClipPlanes[6][4];
	bool bDrawClipPlanesOverride = false;
	uint32_t drawClipMask = m_nClipPlaneMask;
	const auto addClipPlane = [&]( const float *pPlane )
	{
		if ( !bDrawClipPlanesOverride )
		{
			memcpy( drawClipPlanes, m_WorldClipPlanes, sizeof( drawClipPlanes ) );
			bDrawClipPlanesOverride = true;
		}
		for ( size_t i = 0; i < ARRAYSIZE( drawClipPlanes ); ++i )
			if ( !( drawClipMask & ( 1u << i ) ) )
			{
				memcpy( drawClipPlanes[i], pPlane, sizeof( drawClipPlanes[i] ) );
				drawClipMask |= 1u << i;
				return true;
			}
		return false;
	};
	if ( m_HeightClipMode != MATERIAL_HEIGHTCLIPMODE_DISABLE )
	{
		const bool bAbove = m_HeightClipMode == MATERIAL_HEIGHTCLIPMODE_RENDER_ABOVE_HEIGHT;
		const float heightPlane[4] = { 0.f, 0.f, bAbove ? 1.f : -1.f, bAbove ? -m_flHeightClipZ : m_flHeightClipZ };
		if ( !addClipPlane( heightPlane ) )
		{
			Warning( "ShaderAPIDX12: no free shader user clip plane for height clipping\n" );
			return;
		}
	}
	if ( m_bFastClipEnabled && !addClipPlane( m_FastClipPlane ) )
	{
		Warning( "ShaderAPIDX12: no free shader user clip plane for fast clipping\n" );
		return;
	}
	const float( *pClipPlanes )[4] = bDrawClipPlanesOverride ? drawClipPlanes : m_WorldClipPlanes;
	// Pipeline-state memo: a mesh draw whose pipeline inputs equal the previous successful mesh draw in
	// this recording reuses its shader records, translated variants, input layout and PSO. The slow path
	// clears the memo before it can switch any record's active variant and stores it only on success.
	// Bit 3 distinguishes the SUN-only IA override in both pipeline memos and input-layout caches.
	const uint8_t meshStreamFlags = static_cast<uint8_t>( ( meshStreams ? ( ( bindings[1].buffer ? 1 : 0 ) | ( bindings[2].buffer ? 2 : 0 ) | ( flexWrinkle ? 4 : 0 ) ) : 0 ) | ( sunCoordinateInput ? 8 : 0 ) );
	// Texture dimensions (not identities) are the only texture inputs of pipeline selection.
	ShaderRasterStateDX12 raster{};
	uint32_t textureTypesPacked = 0;
	if ( !vsRecord || !psRecord || !vsRecord->legacyBytecode.IsEmpty() || !psRecord->legacyBytecode.IsEmpty() )
	{
	for ( size_t i = 0; i < ARRAYSIZE( m_BoundTextures ); ++i )
	{
		const ShaderAPITextureHandle_t handle = m_BoundTextures[i];
		if ( !handle )
			continue;
		// Handles are never reused for a different texture; DeleteTexture drops cached entries.
		if ( m_TextureTypeHandles[i] == handle )
		{
			raster.textureTypes[i] = m_TextureTypeValues[i];
			continue;
		}
		const PreparedTextureSlot &slot = m_PreparedTextureSlots[i];
		const TextureRecord *texture = slot.valid && slot.record && slot.handle == handle ? slot.record : FindTexture( handle );
		if ( texture )
		{
			raster.textureTypes[i] = ( texture->flags & TEXTURE_CREATE_CUBEMAP ) ? 2 : ( texture->depth > 1 ? 3 : 1 );
			m_TextureTypeHandles[i] = handle;
			m_TextureTypeValues[i] = raster.textureTypes[i];
		}
	}
	for ( unsigned i = 0; i < 16; ++i )
		textureTypesPacked |= static_cast<uint32_t>( raster.textureTypes[i] ) << ( 2 * i );
	}
	// PBR c4.x (g_Flags1.x) is nonzero for both cubemap and SSR-only receivers.
	const bool nonEnvmapSsrPayload = ssrPayloadTargets && m_PsFloat[4][0] == 0.0f;
	const bool gbufferColorWrite = m_bColorWriteOverride ? m_bColorWriteOverrideValue : m_ActiveSnapshot.colorWrites;
	const bool gbufferAlphaWrite = m_bAlphaWriteOverride ? m_bAlphaWriteOverrideValue : m_ActiveSnapshot.alphaWrites;
	const bool gbufferDepthOnly = !motionActive && target.depth && ( shadowPass || prepassNullPS || ( !gbufferColorWrite && !gbufferAlphaWrite ) ) && !m_ActiveSnapshot.alphaTest;
	const bool gbufferStencil = m_bGBufferPass && m_ActiveSnapshot.depthWrite && !gbufferDepthOnly && !shadowPass && !motionActive && !contactReplay && !depthPrepass && !skyboxDraw && !m_bStencilEnabled && !m_ActiveSnapshot.stencil;
	PipelineSignatureDX12 signature;
	memset( &signature, 0, sizeof( signature ) );
	const bool memoEligible = meshStreams && m_hActiveSnapshotId >= 0;
	bool memoHit = false;
	PipelineMemoDX12 *memoSlot = nullptr;
	if ( memoEligible )
	{
		signature.resolveEpoch = m_nNamedResolveEpoch;
		signature.snapshot = m_hActiveSnapshotId;
		signature.vs = reinterpret_cast<uint64_t>( vsRecord );
		signature.ps = reinterpret_cast<uint64_t>( psRecord );
		signature.gs = geometryShader ? reinterpret_cast<uint64_t>( geometryShader ) :
		                                reinterpret_cast<uint64_t>( m_hBoundGS );
		signature.textureTypes = textureTypesPacked;
		signature.format = static_cast<uint64_t>( format );
		signature.layoutKey = m_nSourceLayoutTranslationKey;
		signature.policy = m_nUnusedVertexFields;
		for ( size_t i = 0; i < ARRAYSIZE( m_UnusedTextureCoordinates ); ++i )
			if ( m_UnusedTextureCoordinates[i] )
				signature.policy |= uint64_t( 1 ) << ( 32 + i );
		signature.instanceCount = bindings[0].repetitions;
		signature.primitive = static_cast<uint32_t>( primitive );
		signature.streamFlags = meshStreamFlags;
		signature.motionPass = ( motionActive ? 1u : 0u ) | ( highresMap ? 2u : 0u ) | ( depthPrepass ? 4u : 0u ) | ( prepassReadOnly ? 8u : 0u );
		signature.motionPass |= ( gbufferTargets ? 16u : 0u ) | ( ssrPayloadTargets ? 32u : 0u ) |
			( shadowPass ? 64u : 0u ) | ( prepassNullPS ? 128u : 0u );
		signature.clipMask = drawClipMask;
		memcpy( signature.colorFormats, target.colorFormats, sizeof( signature.colorFormats ) );
		signature.depthFormat = target.depthFormat;
		signature.colorCount = target.colorCount;
		signature.samples = target.sampleCount;
		signature.quality = target.sampleQuality;
		signature.hasDepth = target.depth != nullptr;
		memcpy( &signature.rasterState, &m_RasterState, sizeof( m_RasterState ) );
		signature.rasterOverride = m_bRasterOverride;
		signature.shadeMode = m_ShadeMode;
		signature.fogMode = m_FogMode;
		signature.pixelFog = ShouldUsePixelFog();
		signature.cullMode = m_CullMode;
		signature.stencilEnabled = skyboxDraw || m_bStencilEnabled;
		signature.stencilCompare = skyboxDraw ? STENCILCOMPARISONFUNCTION_EQUAL : m_StencilCompare;
		signature.stencilFail = skyboxDraw ? STENCILOPERATION_KEEP : m_StencilFailOp;
		signature.stencilDepthFail = skyboxDraw ? STENCILOPERATION_KEEP : m_StencilDepthFailOp;
		signature.stencilPass = skyboxDraw ? STENCILOPERATION_KEEP : m_StencilPassOp;
		signature.stencilReadMask = skyboxDraw ? kSkyboxStencilBit : m_nStencilReadMask;
		signature.stencilWriteMask = skyboxDraw ? 0 : m_nStencilWriteMask;
		signature.gbufferPass = gbufferStencil ? 1u : 0u;
		signature.nonEnvmapSsrPayload = nonEnvmapSsrPayload ? 1u : 0u;
		signature.contactReplay = contactReplay ? 1u : 0u;
		signature.skyboxDraw = skyboxDraw ? 1u : 0u;
		signature.alphaToCoverage = m_bAlphaToCoverage;
		signature.colorWriteOverride = m_bColorWriteOverride;
		signature.colorWriteValue = m_bColorWriteOverrideValue;
		signature.alphaWriteOverride = m_bAlphaWriteOverride;
		signature.alphaWriteValue = m_bAlphaWriteOverrideValue;
		signature.overrideDepthEnable = m_bOverrideDepthEnable;
		signature.overrideDepthValue = m_bOverrideDepthValue;
		signature.forceDepthEquals = m_bForceDepthEquals;
		signature.shadowSlope = m_FastFloatParams[0];
		signature.shadowDepth = m_FastFloatParams[1];
		if ( m_pShaderUtil )
		{
			const MaterialSystem_Config_t &config = m_pShaderUtil->GetConfig();
			signature.reverseDepth = config.bReverseDepth;
			signature.slopeDecal = config.m_SlopeScaleDepthBias_Decal;
			signature.slopeNormal = config.m_SlopeScaleDepthBias_Normal;
			signature.depthDecal = config.m_DepthBias_Decal;
			signature.depthNormal = config.m_DepthBias_Normal;
		}
		memoSlot = &m_PipelineMemos[Mix32HashFunctor()( static_cast<uint32_t>( signature.snapshot ) * 0x9E3779B1u ^ static_cast<uint32_t>( signature.vs >> 4 ) ^ static_cast<uint32_t>( signature.ps >> 4 ) * 31u ^ static_cast<uint32_t>( signature.textureTypes ) ^ static_cast<uint32_t>( signature.format ) ^ ( uint32_t( signature.streamFlags ) << 24 ) ^ signature.motionPass * 0x85ebca6bu ) & ( ARRAYSIZE( m_PipelineMemos ) - 1 )];
		// Records may have switched translated variant since the entry was stored; require the stored ones.
		// A shader alternating between translated variants (e.g. fog or clip state) still hits: the stored
		// variants are reactivated, which is exactly what the slow path's EnsureTranslated would do.
		memoHit = memoSlot->epoch == m_nPipelineMemoEpoch && memoSlot->psoEpoch == m_Pipeline.PipelineEpoch() && !memcmp( &signature, &memoSlot->signature, sizeof( signature ) ) &&
		    ( ( !shadowPass && !motionActive && vsRecord && psRecord && vsRecord->dxil && psRecord->dxil &&
		        m_hBoundGS == GEOMETRY_SHADER_HANDLE_INVALID ) ||
		      ( ActivateTranslatedVariant( memoSlot->vs, memoSlot->vsVariant ) && ( !memoSlot->ps || ActivateTranslatedVariant( memoSlot->ps, memoSlot->psVariant ) ) ) );
	}
	bool depthOnly = false, generatedVS = false, generatedPS = false, zeroInput = false, geometryStage = false;
	D3D12_SHADER_BYTECODE geometryCode{};
	uint64_t geometryIdentity = 0, geometryVariant = 0;
	if ( memoHit )
	{
		vsRecord = memoSlot->vs;
		psRecord = memoSlot->ps;
		geometryStage = memoSlot->geometryStage;
		depthOnly = memoSlot->depthOnly;
		generatedVS = memoSlot->generatedVS;
		generatedPS = memoSlot->generatedPS;
		zeroInput = memoSlot->zeroInput;
		if ( depthPrepass )
			++( depthOnly ? m_DrawStats.prepassNullPSDraws : m_DrawStats.prepassShadedDraws );
	}
	else
	{
		raster.clipPlaneMask = drawClipMask;
		raster.alphaTest = m_ActiveSnapshot.alphaTest;
		raster.alphaFunction = static_cast<uint32_t>( m_ActiveSnapshot.alphaFunction ) + 1;
		// HDR sky behind nearly opaque, 8-bit legacy horizon fades can make a one-code alpha error visible.
		// Only straight-alpha translucency in the skybox needs the opaque endpoint restored.
		raster.stabilizeSkyAlpha = skyboxDraw && !raster.alphaTest && m_ActiveSnapshot.translucent &&
			m_ActiveSnapshot.blendSource == SHADER_BLEND_SRC_ALPHA && m_ActiveSnapshot.blendDestination == SHADER_BLEND_ONE_MINUS_SRC_ALPHA;
		raster.shadeMode = m_ShadeMode == SHADER_FLAT ? 1 : 2;
		raster.fog = m_ActiveSnapshot.fogMode != SHADER_FOGMODE_DISABLED && m_FogMode != MATERIAL_FOG_NONE && !ShouldUsePixelFog();
		raster.fogTableMode = 0;
		raster.comparisonPixelSamplers = m_ActiveSnapshot.comparisonSamplerMask;
		raster.fillMode = m_bRasterOverride ? ( m_RasterState.m_FillMode == SHADER_FILL_WIREFRAME ? 2 : 3 ) : ( m_ActiveSnapshot.polyFront == SHADER_POLYMODE_POINT ? 1 : ( m_ActiveSnapshot.polyFront == SHADER_POLYMODE_LINE ? 2 : 3 ) );
		raster.primitiveType = primitive == MATERIAL_POINTS ? 1 : ( primitive == MATERIAL_LINES ? 2 : ( primitive == MATERIAL_LINE_STRIP ? 3 : ( primitive == MATERIAL_TRIANGLE_STRIP ? 5 : 4 ) ) );
		depthOnly = !motionActive && target.depth && ( shadowPass || prepassNullPS || ( !( m_bColorWriteOverride ? m_bColorWriteOverrideValue : m_ActiveSnapshot.colorWrites ) && !( m_bAlphaWriteOverride ? m_bAlphaWriteOverrideValue : m_ActiveSnapshot.alphaWrites ) ) ) && !m_ActiveSnapshot.alphaTest;
		if ( depthPrepass )
			++( depthOnly ? m_DrawStats.prepassNullPSDraws : m_DrawStats.prepassShadedDraws );
		if ( depthOnly )
			psRecord = nullptr;
		generatedVS = !vsRecord;
		generatedPS = !psRecord && !depthOnly;
		uint32_t fixedHighresMask = 0;
		if ( highresMap && !shadowPass && !motionActive && generatedPS )
		{
			const FixedFunctionStateDX12 &fixed = m_ActiveSnapshot.fixed;
			const unsigned count = fixed.customPipe ? unsigned( clamp( fixed.texCoordCount, 0, 16 ) ) : 16u;
			for ( unsigned stage = 0; stage < count; ++stage )
			{
				const bool rgb = !fixed.customPipe || ( fixed.colorOp[stage] != SHADER_TEXOP_DISABLE &&
					( fixed.colorArg1[stage] == SHADER_TEXARG_TEXTURE || fixed.colorArg2[stage] == SHADER_TEXARG_TEXTURE ) );
				if ( !fixed.textureEnabled[stage] || !rgb ) continue;
				if ( stage < 4 && ( fixed.drawFlags & ( SHADER_DRAW_LIGHTMAP_TEXCOORD0 << stage ) ) )
					fixedHighresMask |= 1u << stage;
				else
				{
					const TextureRecord *texture = FindTexture( m_BoundTextures[stage] );
					if ( texture && texture->highresPage != 0xffffffffu )
					{
						m_pDevice->Highres().DisableMap( "fixed lightmap RGB stage lacks an explicit lightmap coordinate role" );
						return;
					}
				}
			}
		}
		auto fixedShader = [&]( bool pixel ) -> ShaderRecordDX12 *
		{
			uint32_t textureTypes = 0;
			uint64_t linkage = 1469598103934665603ull;
			if ( pixel )
			{
				for ( unsigned i = 0; i < 16; ++i )
					textureTypes |= static_cast<uint32_t>( raster.textureTypes[i] ) << ( 2 * i );
				if ( vsRecord )
					for ( const ShaderLinkageDX12 &output : vsRecord->translated.outputLinkage )
					{
						linkage ^= output.usage | ( uint64_t( output.usageIndex ) << 8 ) | ( uint64_t( output.registerIndex ) << 16 ) | ( uint64_t( output.writeMask ) << 24 );
						linkage *= 1099511628211ull;
					}
			}
			if ( pixel )
			{
				linkage ^= static_cast<uint64_t>( m_ShadeMode );
				linkage *= 1099511628211ull;
			}
			const bool earlyDepth = pixel && fixedHighresMask &&
				CanUseEarlyDepthDX12( m_ActiveSnapshot.fixed.alphaTest, m_ActiveSnapshot.alphaToCoverage, m_bAlphaToCoverage );
			const FixedShaderKey key{ m_hActiveSnapshotId, format, pixel, textureTypes, fixedHighresMask, pixel ? linkage : 0, earlyDepth };
			const uint32_t found = m_FixedShaders.Find( key );
			if ( found != m_FixedShaders.InvalidIndex() )
				return m_FixedShaders[found];
			FixedFunctionStateDX12 state = m_ActiveSnapshot.fixed;
			state.highresSamplerMask = fixedHighresMask;
			state.earlyDepth = earlyDepth;
			state.format = format;
			state.flatShade = m_ShadeMode == SHADER_FLAT;
			memcpy( state.textureTypes, raster.textureTypes, sizeof( state.textureTypes ) );
			ShaderRecordDX12 *pRecord = CreateFixedFunctionShaderDX12( m_pDevice, state, pixel, vsRecord ? &vsRecord->translated.outputLinkage : nullptr );
			if ( !pRecord )
			{
				if ( highresMap ) m_pDevice->Highres().DisableMap( "fixed highres shader compilation failed" );
				Warning( "ShaderAPIDX12: unable to compile generated %s shader\n", pixel ? "pixel" : "vertex" );
				return nullptr;
			}
			m_FixedShaders.Insert( key, pRecord );
			return pRecord;
		};
		if ( generatedVS )
		{
			vsRecord = fixedShader( false );
			if ( !vsRecord )
			{
				if ( sunCoordinateInput ) m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_SHADER_UNAVAILABLE );
				return;
			}
		}
		const bool needsTranslationKey = ( vsRecord && !vsRecord->legacyBytecode.IsEmpty() ) || ( psRecord && !psRecord->legacyBytecode.IsEmpty() );
		uint64_t translationStateKey = 0;
		if ( needsTranslationKey )
		{
			const uint64_t layoutTranslationKey = meshStreams ? m_nSourceLayoutTranslationKey : TranslationLayoutKey( sourceLayout );
			// Compare only declared bytes; tail padding is indeterminate and would merely cause a recompute.
			constexpr size_t rasterBytes = offsetof( ShaderRasterStateDX12, stabilizeSkyAlpha ) + sizeof( bool );
			if ( m_bTranslationKeyMemoValid && m_nTranslationKeyMemoLayout == layoutTranslationKey && !memcmp( &m_TranslationKeyMemoRaster, &raster, rasterBytes ) )
				translationStateKey = m_nTranslationKeyMemo;
			else
			{
				translationStateKey = TranslationStateKey( layoutTranslationKey, raster );
				m_TranslationKeyMemoRaster = raster;
				m_nTranslationKeyMemoLayout = layoutTranslationKey;
				m_nTranslationKeyMemo = translationStateKey;
				m_bTranslationKeyMemoValid = true;
			}
		}
		if ( !EnsureTranslated( vsRecord, false, sourceLayout, nullptr, 0, 0, raster, translationStateKey, m_pDevice->Signer() ) )
		{
			if ( sunCoordinateInput ) m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_SHADER_UNAVAILABLE );
			return;
		}
		if ( !ReflectRecordInputsDX12( vsRecord ) )
		{
			if ( sunCoordinateInput || m_pDevice->Lighting().ReceiverFeatureGeneration() ) m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_SHADER_UNAVAILABLE );
			return;
		}
		if ( geometryShader )
		{
			geometryCode = geometryShader->bytecode;
			geometryIdentity = reinterpret_cast<uint64_t>( geometryShader );
		}
		else if ( m_hBoundGS != GEOMETRY_SHADER_HANDLE_INVALID )
		{
			const ShaderRecordDX12 *geometry = reinterpret_cast<ShaderRecordDX12 *>( m_hBoundGS );
			geometryCode = geometry->Bytecode();
			geometryIdentity = geometry->identity;
			geometryVariant = geometry->activeVariantKey;
		}
		else if ( !hullShader && raster.fillMode == 1 && raster.primitiveType >= 4 )
		{
			const uint32_t rasterKey = raster.primitiveType | ( raster.fillMode << 4 ) | ( raster.clipPlaneMask << 8 );
			CUtlBlockVector<ShaderRecordDX12::GeometryVariant> &variants = vsRecord->geometryVariants;
			int index = 0;
			for ( ; index < variants.Count(); ++index )
				if ( variants[index].vertexVariant == vsRecord->activeVariantKey && variants[index].rasterKey == rasterKey )
					break;
			if ( index == variants.Count() )
			{
				ShaderTranslationResultDX12 result;
				CShaderTranslatorDX12 translator;
				CUtlString error;
				const CUtlVector<ShaderLinkageDX12> &outputs = vsRecord->translated.outputLinkage;
				if ( !translator.GenerateGeometry( outputs.Base(), outputs.Count(), raster, m_pDevice->Signer(), result, error ) )
				{
					Warning( "ShaderAPIDX12: point-fill geometry conversion failed: %s\n", error.Get() );
					return;
				}
				ShaderRecordDX12::GeometryVariant &variant = variants[variants.AddToTail()];
				variant.vertexVariant = vsRecord->activeVariantKey;
				variant.rasterKey = rasterKey;
				variant.result.Swap( result );
			}
			const CUtlVector<uint8_t> &code = variants[index].result.bytecode;
			geometryCode = { code.Base(), static_cast<SIZE_T>( code.Count() ) };
			geometryIdentity = vsRecord->identity;
			geometryVariant = static_cast<uint64_t>( index ) + 1;
		}
		geometryStage = geometryCode.BytecodeLength != 0;
		if ( generatedPS )
		{
			psRecord = fixedShader( true );
			if ( !psRecord )
				return;
		}
		if ( psRecord )
		{
			CUtlVector<ShaderLinkageDX12> &linkage = vsRecord->translated.outputLinkage;
			if ( !vsRecord->linkageHashValid || vsRecord->linkageHashVariant != vsRecord->activeVariantKey )
			{
				uint64_t hash = 1469598103934665603ull;
				const auto mix = [&]( uint64_t value )
				{
					hash ^= value;
					hash *= 1099511628211ull;
				};
				for ( const ShaderLinkageDX12 &output : linkage )
				{
					mix( output.usage );
					mix( output.usageIndex );
					mix( output.registerIndex );
					mix( output.writeMask );
					mix( output.centroid );
				}
				vsRecord->linkageHash = hash;
				vsRecord->linkageHashVariant = vsRecord->activeVariantKey;
				vsRecord->linkageHashValid = true;
			}
			if ( !EnsureTranslated( psRecord, true, sourceLayout, linkage.Base(), linkage.Count(), vsRecord->linkageHash, raster, translationStateKey, m_pDevice->Signer() ) )
				return;
		}
		if ( !ReflectRecordInputsDX12( psRecord ) )
		{
			if ( highresMap ) m_pDevice->Highres().DisableMap( "highres participating shader reflection failed" );
			else if ( m_pDevice->Lighting().ReceiverFeatureGeneration() ) m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_SHADER_UNAVAILABLE );
			return;
		}
	}
	{
		// Layout and fold-payload validity belong to the live material, not the cached PSO.
		// A native record's space-1 cbuffers must be engine blocks with the backend layout or material blocks
		// written through the bridge with the same layout hash; anything else rejects the draw before PSO creation.
		auto validateNative = [&]( ShaderRecordDX12 *record, bool pixel ) -> bool
		{
			if ( !record || !record->legacyBytecode.IsEmpty() )
				return true;
			const char *stageName = pixel ? "PS" : "VS";
			const char *logical = ( pixel ? m_ActiveSnapshot.pixelShaderName : m_ActiveSnapshot.vertexShaderName ).c_str();
			const int staticIndex = pixel ? m_ActiveSnapshot.staticPixelIndex : m_ActiveSnapshot.staticVertexIndex, dynamicIndex = pixel ? m_nPixelShaderIndex : m_nVertexShaderIndex;
			for ( const ShaderRecordDX12::NativeCBufferBindingDX12 &binding : record->nativeCBuffers )
			{
				// Space 0 is the existing native-source contract (Source register banks at root b0-b5); space 1 is the named-block ABI.
				if ( binding.registerSpace != 1 )
					continue;
				if ( binding.engineBlock )
				{
					if ( binding.foldPayload )
					{
						const NamedShaderComboDX12 *combo = m_BoundNamedCombos[pixel ? 1 : 0];
						if ( !combo || !combo->folded || !( pixel ? m_bBoundPixelShaderIsNamed : m_bBoundVertexShaderIsNamed ) )
						{
							Warning( "ShaderAPIDX12: shader %s reflects a fold cbuffer without an original combo payload\n", logical );
							return false;
						}
					}
					if ( pixel != record->stagePixel || !binding.engineLayoutMatches )
					{
						Warning( "ShaderAPIDX12: native %s shader %s (static %d dynamic %d abi %016llx) engine cbuffer %s b%u size %u does not match the backend layout\n", stageName, logical, staticIndex, dynamicIndex, static_cast<unsigned long long>( record->nativeAbiHash ), binding.name.Get(), binding.shaderRegister, binding.byteSize );
						return false;
					}
					continue;
				}
				const unsigned firstMaterial = pixel ? 1u : 2u;
				const NativeCBufferSlotDX12 *slot = nullptr;
				if ( binding.shaderRegister >= firstMaterial && binding.shaderRegister <= 7u )
					slot = pixel ? &m_NativePSBlocks[binding.shaderRegister - 1] : &m_NativeVSBlocks[binding.shaderRegister - 2];
				if ( !slot || !slot->written || slot->layoutHash != binding.layoutHash || slot->byteSize != binding.byteSize )
				{
					Warning( "ShaderAPIDX12: native %s shader %s (static %d dynamic %d abi %016llx) material cbuffer %s b%u,space1 expected layout %016llx size %u, bound %016llx size %u\n", stageName, logical, staticIndex, dynamicIndex, static_cast<unsigned long long>( record->nativeAbiHash ), binding.name.Get(), binding.shaderRegister, static_cast<unsigned long long>( binding.layoutHash ), binding.byteSize,
					    static_cast<unsigned long long>( slot && slot->written ? slot->layoutHash : 0 ), slot && slot->written ? slot->byteSize : 0u );
					return false;
				}
			}
			return true;
		};
		if ( !validateNative( vsRecord, false ) || !validateNative( psRecord, true ) )
		{
			if ( highresMap ) m_pDevice->Highres().DisableMap( "highres native material constant ABI mismatch" );
			else if ( m_pDevice->Lighting().ReceiverFeatureGeneration() ) m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_SHADER_UNAVAILABLE );
			return;
		}
	}
	// Validate roles only for samplers used by the actual pixel program. Before
	// first translation the binding mask conservatively includes every slot;
	// e.g. a post combo with one LUT must not inspect a previous draw's lightmap
	// handle in an unused LUT slot.
	if ( highresMap && !shadowPass && !motionActive && psRecord && !psRecord->samplerRolesReady )
	{
		const uint32_t usedSamplers = psRecord->legacyBytecode.IsEmpty() ? psRecord->nativeSamplerMask :
			psRecord->translated.usedSamplerMask;
		for ( unsigned sampler = 0; sampler < 16; ++sampler )
			if ( ( usedSamplers & ( 1u << sampler ) ) && m_ActiveSnapshot.fixed.textureEnabled[sampler] )
			{
				const TextureRecord *texture = FindTexture( m_BoundTextures[sampler] );
				if ( texture && texture->highresPage != 0xffffffffu )
				{
					char reason[256];
					V_snprintf( reason, sizeof( reason ), "lightmap shader %s sampler %u lacks explicit sampler-role metadata",
						m_ActiveSnapshot.pixelShaderName.c_str(), sampler );
					m_pDevice->Highres().DisableMap( reason );
					return;
				}
			}
	}
	// c3 belongs to CPU flex only for a VS consuming POSITION1; postprocess/custom shaders may
	// legitimately use the same register for material data. Classification is cached at legacy
	// translation/native reflection and follows the actual selected variant, including memo restores.
	if ( vsRecord->translated.cpuFlexInput )
	{
		// Legacy translated IA signatures omit missing streams; original declaration metadata
		// above still identifies the flex consumer and clears stale enables on an unflexed draw.
		// A float3 POSITION1 defaults w to 1 in IA, so only a real wrinkle channel may enable .y.
		const float flexScale[4] = { meshStreams && bindings[2].buffer ? 1.f : 0.f, meshStreams && flexWrinkle ? 1.f : 0.f, 0.f, 0.f };
		SetVertexShaderConstant( VERTEX_SHADER_FLEXSCALE, flexScale, 1 );
	}
	if ( sunCoordinateInput )
	{
		// A stale shader must not silently ignore the proven coordinates, including on memo hits.
		unsigned carrierInputs = 0;
		bool compatible = vsRecord && vsRecord->inputSignatureReady && vsRecord->inputSignature.Count() <= MAX_VERTEX_INPUTS_DX12;
		if ( compatible )
			for ( const ShaderInputElementDX12 &input : vsRecord->inputSignature )
				if ( !V_stricmp( input.semantic.Get(), "SUNVISIBILITY" ) && input.semanticIndex == 0 )
				{
					++carrierInputs;
					compatible = compatible && input.format == DXGI_FORMAT_R32G32B32A32_FLOAT;
				}
		for ( uint32_t i = 0; i < sourceLayout.inputCount; ++i )
			if ( !V_stricmp( sourceLayout.inputs[i].semantic, "SUNVISIBILITY" ) && sourceLayout.inputs[i].semanticIndex == 0 )
				compatible = false; // This semantic is owned exclusively by the backend, not engine streams.
		if ( !compatible || carrierInputs != 1 )
		{
			m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_SHADER_UNAVAILABLE );
			return;
		}
	}
	const auto constants = [&]( ShaderRecordDX12 *record, bool pixel, bool generated ) -> bool
	{
		ZoneNamedN( derivedConstants, "DX12 DerivedConstants", DX12_DRAW_ZONES_ACTIVE );
		const unsigned first = pixel ? 3 : 0, descriptor = pixel ? 4 : 0;
		if ( !record )
		{
			for ( unsigned bank = 0; bank < 3; ++bank )
			{
				bindingInput.constantVersions[first + bank] = 1;
				bindingInput.constantShaderIds[first + bank] = 0;
				bindingInput.consumedRegisters[first + bank] = 0;
				bindingInput.constantData[descriptor + bank] = nullptr;
				bindingInput.constantSizes[descriptor + bank] = 0;
			}
			return true;
		}
		// Compact per-variant layout on the record's first cache line: avoids touching translated metadata per draw.
		if ( !record->constantLayoutValid || record->constantLayoutVariant != record->activeVariantKey )
		{
			if ( record->legacyBytecode.IsEmpty() )
				memcpy( record->constantCounts, record->nativeConstantRegisters, sizeof( record->constantCounts ) );
			else
			{
				record->constantCounts[0] = record->translated.maxFloatConstants;
				record->constantCounts[1] = record->translated.maxIntConstants;
				record->constantCounts[2] = record->translated.maxBoolConstants;
			}
			record->inlineConstantMask = 0;
			for ( unsigned bank = 0; bank < 3; ++bank )
				if ( !record->translated.inlineConstants[bank].IsEmpty() )
					record->inlineConstantMask |= 1u << bank;
			record->constantLayoutVariant = record->activeVariantKey;
			record->constantLayoutValid = true;
		}
		uint32_t floatCount = record->constantCounts[0];
		if ( !pixel && extraStages )
		{
			if ( geometryShader )
				floatCount = MAX( floatCount, geometryShader->floatRegisters );
			if ( hullShader )
				floatCount = MAX( floatCount, MAX( hullShader->floatRegisters, domainShader->floatRegisters ) );
		}
		const uint32_t counts[] = { floatCount, record->constantCounts[1], record->constantCounts[2] };
		if ( pixel && m_LegacyRowMask && ( counts[0] > 40 || record->gameRegisters ) ) MaterializeLegacyRows();
		const uint32_t inlineMask = record->inlineConstantMask;
		ShaderRecordDX12::DerivedConstants &derived = record->derived;
		for ( unsigned bank = 0; bank < 3; ++bank )
		{
			uint64_t version = m_ConstantVersions[first + bank];
			if ( generated )
				version += pixel ? m_nFixedPSVersion + m_ConstantVersions[0] : m_nFixedVSVersion;
			if ( generated && !pixel && bank == 1 )
				version = m_nFixedVSVersion;
			bindingInput.constantVersions[first + bank] = version;
			// Unpatched banks are the same API register file across shaders. Inline definitions
			// belong to the original program, not its raster/linkage translation variant.
			const bool hasInline = ( inlineMask >> bank ) & 1;
			bindingInput.constantShaderIds[first + bank] = ( generated || hasInline ) ? record->identity : 0;
			bindingInput.consumedRegisters[first + bank] = counts[bank];
			if ( bank == 0 )
			{
				const float( *source )[4] = pixel ? m_PsFloat : m_VsFloat;
				const size_t available = pixel ? ARRAYSIZE( m_PsFloat ) : ARRAYSIZE( m_VsFloat );
				if ( counts[bank] > available )
					return false;
				const bool patch = generated || hasInline;
				if ( patch )
				{
					const bool changed = derived.versions[bank] != version;
					derived.versions[bank] = version;
					if ( changed )
					{
						derived.floats.SetCount( counts[bank] );
						if ( counts[bank] )
							memcpy( derived.floats.Base(), source, counts[bank] * sizeof( source[0] ) );
						for ( const ShaderInlineConstantDX12 &constant : record->translated.inlineConstants[bank] )
							if ( constant.registerIndex < counts[bank] )
								memcpy( derived.floats[constant.registerIndex].Base(), constant.words, 16 );
						if ( generated && !pixel )
						{
							if ( derived.floats.Count() > 1 )
								derived.floats[1].Init( m_AmbientLight.x, m_AmbientLight.y, m_AmbientLight.z, 0.f );
							for ( int face = 0; face < static_cast<int>( ARRAYSIZE( m_AmbientCube ) ) && 21 + face < derived.floats.Count(); ++face )
								memcpy( derived.floats[21 + face].Base(), m_AmbientCube[face], sizeof( m_AmbientCube[face] ) );
						}
						else if ( generated )
						{
							const auto set = [&]( size_t index, float x, float y, float z, float w )
							{
								if ( index < static_cast<size_t>( derived.floats.Count() ) )
									derived.floats[static_cast<int>( index )].Init( x, y, z, w );
							};
							set( 0, m_Color.x, m_Color.y, m_Color.z, m_flColorAlpha );
							set( 1, 0.f, 0.f, 0.f, m_ActiveSnapshot.alphaReference );
							const VMatrix &projection = m_Matrices[MATERIAL_PROJECTION];
							set( 2, projection[2][2], projection[2][3], projection[3][2], projection[3][3] );
							set( 28, m_flFogStart, m_flFogEnd, m_flFogEnd != m_flFogStart ? 1.f / ( m_flFogEnd - m_flFogStart ) : 1.f, m_FogMode == MATERIAL_FOG_NONE ? 0.f : m_flFogMaxDensity );
							set( 29, m_RasterFogColor[0], m_RasterFogColor[1], m_RasterFogColor[2], 0.f );
						}
					}
					bindingInput.constantData[descriptor + bank] = derived.floats.Base();
				}
				else
					bindingInput.constantData[descriptor + bank] = source;
				bindingInput.constantSizes[descriptor + bank] = counts[bank] * 16;
			}
			else if ( bank == 1 )
			{
				const int( *source )[4] = pixel ? m_PsInt : m_VsInt;
				if ( generated && !pixel )
				{
					if ( counts[bank] > 40 )
						return false;
					const bool changed = derived.versions[bank] != version;
					derived.versions[bank] = version;
					if ( changed )
					{
						derived.integers.SetCount( counts[bank] );
						for ( unsigned stage = 0; stage < 8; ++stage )
						{
							for ( unsigned row = 0; row < 4 && stage * 4 + row < counts[bank]; ++row )
								memcpy( derived.integers[stage * 4 + row].Base(), m_Matrices[MATERIAL_TEXTURE0 + stage][row], 16 );
							const float flags[4] = { m_TextureTransformEnabled[stage] ? 1.f : 0.f, m_TextureTransformProjected[stage] ? 1.f : 0.f, static_cast<float>( m_TextureTransformDimension[stage] ), 0.f };
							if ( 32 + stage < counts[bank] )
								memcpy( derived.integers[32 + stage].Base(), flags, 16 );
						}
					}
					bindingInput.constantData[descriptor + bank] = derived.integers.Base();
				}
				else
				{
					if ( counts[bank] > 16 )
						return false;
					if ( !hasInline )
						bindingInput.constantData[descriptor + bank] = source;
					else
					{
						const bool changed = derived.versions[bank] != version;
						derived.versions[bank] = version;
						if ( changed )
						{
							derived.integers.SetCount( counts[bank] );
							if ( counts[bank] )
								memcpy( derived.integers.Base(), source, counts[bank] * sizeof( source[0] ) );
							for ( const ShaderInlineConstantDX12 &constant : record->translated.inlineConstants[bank] )
								if ( constant.registerIndex < counts[bank] )
									memcpy( derived.integers[constant.registerIndex].Base(), constant.words, 16 );
						}
						bindingInput.constantData[descriptor + bank] = derived.integers.Base();
					}
				}
				bindingInput.constantSizes[descriptor + bank] = counts[bank] * 16;
			}
			else
			{
				if ( counts[bank] > 16 )
					return false;
				if ( !counts[bank] )
				{
					bindingInput.constantData[descriptor + bank] = nullptr;
					bindingInput.constantSizes[descriptor + bank] = 0;
					continue;
				}
				const bool changed = derived.versions[bank] != version;
				derived.versions[bank] = version;
				if ( changed )
				{
					derived.booleans.SetCount( counts[bank] );
					for ( unsigned i = 0; i < counts[bank]; ++i )
						derived.booleans[i] = ( pixel ? m_PsBool[i] : m_VsBool[i] ) ? 1u : 0u;
					for ( const ShaderInlineConstantDX12 &constant : record->translated.inlineConstants[bank] )
						if ( constant.registerIndex < counts[bank] )
							derived.booleans[constant.registerIndex] = constant.words[0];
				}
				bindingInput.constantData[descriptor + bank] = derived.booleans.Base();
				bindingInput.constantSizes[descriptor + bank] = counts[bank] * sizeof( uint32_t );
			}
		}
		return true;
	};
	if ( !constants( vsRecord, false, generatedVS ) || !constants( psRecord, true, generatedPS ) )
	{
		Warning( "ShaderAPIDX12: shader constant bank exceeds its source register range\n" );
		return;
	}
	// Pixel extension: fog and alpha reference; field compare, rebuilt only when an input changed.
	{
		const float fogInverse = m_flFogEnd != m_flFogStart ? 1.f / ( m_flFogEnd - m_flFogStart ) : 0.f;
		ShaderPixelExtensionDX12 &pixel = m_PreviousPixelExtension;
		if ( !m_ExtensionVersions[1] || pixel.fogColor[0] != m_RasterFogColor[0] || pixel.fogColor[1] != m_RasterFogColor[1] || pixel.fogColor[2] != m_RasterFogColor[2] || pixel.fogStart != m_flFogStart || pixel.fogEnd != m_flFogEnd ||
		    pixel.fogDistanceInverse != fogInverse || pixel.fogDensity != m_flFogMaxDensity || pixel.alphaReference != m_ActiveSnapshot.alphaReference )
		{
			pixel.fogColor[0] = m_RasterFogColor[0];
			pixel.fogColor[1] = m_RasterFogColor[1];
			pixel.fogColor[2] = m_RasterFogColor[2];
			pixel.fogStart = m_flFogStart;
			pixel.fogEnd = m_flFogEnd;
			pixel.fogDistanceInverse = fogInverse;
			pixel.fogDensity = m_flFogMaxDensity;
			pixel.alphaReference = m_ActiveSnapshot.alphaReference;
			++m_ExtensionVersions[1];
		}
	}
	// Bump matrices change only through SetBumpEnvMatrix; the colour-key buffer is always zero.
	if ( m_bBumpExtensionDirty )
	{
		ShaderBumpExtensionDX12 next = m_PreviousBumpExtension;
		for ( size_t stage = 0; stage < ARRAYSIZE( m_BumpMatrices ); ++stage )
			memcpy( next.matrix[stage], m_BumpMatrices[stage], sizeof( m_BumpMatrices[stage] ) );
		if ( !m_ExtensionVersions[2] || memcmp( &next, &m_PreviousBumpExtension, sizeof( next ) ) )
		{
			m_PreviousBumpExtension = next;
			++m_ExtensionVersions[2];
		}
		m_bBumpExtensionDirty = false;
	}
	if ( !m_ExtensionVersions[3] )
		m_ExtensionVersions[3] = 1;
	// Vertex extension: viewport scale, point size and user clip planes transformed to clip space. Without clip
	// planes (now and in the stored buffer) only the viewport can change it.
	// Native-AA jitter shifts eligible perspective scene draws by (jx, jy) pixels (y down) through the same clip-space
	// epilogue; projection and motion-vector matrices stay unjittered. .xy is the translated/native epilogue (half-pixel
	// offset plus jitter); .zw is the jitter alone for generated fixed-function shaders, which have no half-pixel offset.
	// Generated point-expansion geometry shaders also scale point size by .xy, so those draws stay unjittered.
	float viewportScale[4] = { viewport.Width > 0 ? 1.f / viewport.Width : 1.f, viewport.Height > 0 ? -1.f / viewport.Height : -1.f, 0.f, 0.f };
	const bool legacyGeometryStage = geometryStage && !geometryShader;
	if ( !legacyGeometryStage && UpscalerJitterActive( motionActive ) && viewport.Width > 0 && viewport.Height > 0 )
	{
		viewportScale[2] = 2.f * m_UpscalerJitter[0] / viewport.Width;
		viewportScale[3] = -2.f * m_UpscalerJitter[1] / viewport.Height;
		viewportScale[0] += viewportScale[2];
		viewportScale[1] += viewportScale[3];
	}
	if ( drawClipMask || m_nVertexExtensionClipMask || !m_ExtensionVersions[0] || memcmp( m_PreviousVertexExtension.viewportScale, viewportScale, sizeof( viewportScale ) ) )
	{
		ShaderVertexExtensionDX12 vertexExtension{};
		memcpy( vertexExtension.viewportScale, viewportScale, sizeof( viewportScale ) );
		vertexExtension.pointSize[0] = 1.f;
		if ( drawClipMask )
		{
			ZoneNamedN( clipTransform, "DX12 ClipPlaneTransform", DX12_DRAW_ZONES_ACTIVE );
			VMatrix worldToClip;
			MatrixMultiply( m_Matrices[MATERIAL_PROJECTION], m_bUserClipViewOverride ? m_UserClipView : m_Matrices[MATERIAL_VIEW], worldToClip );
			if ( !m_bClipInverseValid || memcmp( worldToClip.Base(), m_CachedWorldToClip.Base(), sizeof( float ) * 16 ) )
			{
				m_bClipInverseValid = MatrixInverseGeneral( worldToClip, m_CachedClipToWorld );
				if ( !m_bClipInverseValid )
				{
					Warning( "ShaderAPIDX12: cannot transform clip plane through singular projection/view matrix\n" );
					return;
				}
				m_CachedWorldToClip = worldToClip;
			}
			for ( size_t i = 0; i < ARRAYSIZE( m_WorldClipPlanes ); ++i )
				if ( drawClipMask & ( 1u << i ) )
					for ( int c = 0; c < 4; ++c )
						for ( int r = 0; r < 4; ++r )
							vertexExtension.clipPlanes[i][c] += m_CachedClipToWorld[r][c] * pClipPlanes[i][r];
		}
		if ( !m_ExtensionVersions[0] || memcmp( &vertexExtension, &m_PreviousVertexExtension, sizeof( vertexExtension ) ) )
		{
			m_PreviousVertexExtension = vertexExtension;
			++m_ExtensionVersions[0];
		}
		m_nVertexExtensionClipMask = drawClipMask;
	}
	if ( motionActive )
		CommitTransforms();
	// Native records read engine state from space-1 blocks built from the same values the legacy registers hold.
	AssignNativeBlocks( vsRecord, psRecord, legacyGeometryStage, motionActive, drawClipMask, raster.fog,
		depthPrepass && !extraStages );
	bindingInput.constantData[3] = &m_PreviousVertexExtension;
	bindingInput.constantSizes[3] = sizeof( m_PreviousVertexExtension );
	bindingInput.constantData[7] = &m_PreviousPixelExtension;
	bindingInput.constantSizes[7] = sizeof( m_PreviousPixelExtension );
	bindingInput.constantData[8] = &m_PreviousBumpExtension;
	bindingInput.constantSizes[8] = sizeof( m_PreviousBumpExtension );
	static const ShaderColorKeyExtensionDX12 colorKeyExtension{};
	bindingInput.constantData[9] = &colorKeyExtension;
	bindingInput.constantSizes[9] = sizeof( colorKeyExtension );
	for ( unsigned bank = 0; bank < 4; ++bank )
		bindingInput.constantVersions[6 + bank] = m_ExtensionVersions[bank];
	bindingInput.vertexTextures = vertexSamplers != 0;
	bindingInput.geometryStage = geometryStage;
	bindingInput.tessellationStage = hullShader != nullptr;
	bindingInput.lightingVisibilityRequired = !highresMap && !cheapAuxiliary;
	if ( highresMap && !shadowPass && psRecord && psRecord->sunVisibilityAbi )
	{
		m_pDevice->Highres().DisableMap( "new highres receiver shader retains the abandoned sun carrier" );
		return;
	}
	if ( !shadowPass && psRecord && psRecord->lightingAbi && !psRecord->propVisibilityAbi &&
		RequiresStaticPropReceiverShaderDX12( m_ActiveSnapshot.pixelShaderName.c_str() ) )
	{
		m_pDevice->Lighting().RejectUnsupportedLitShader( m_ActiveSnapshot.pixelShaderName.c_str() );
		return;
	}
	// Space 6: ordinary scene draws of a bracket that reads contacts or captures the SSR payload see the bracket's view
	// block (and, with contacts, the private depth copy); translucent scene draws after a bracket whose SSR succeeded see
	// its scene copy and view depth (translucent reflections); every other draw (shadow, motion, sky, the replay itself,
	// off-scene targets, brackets with neither effect) keeps the neutral bindings.
	bindingInput.screenSpaceTable = {};
	bindingInput.screenSpaceView = bindingInput.volumetricConstants = bindingInput.shadowSkyClipConstants = 0;
	const bool sceneTarget = !shadowPass && !motionActive && !contactReplay && !skyboxDraw &&
		m_RenderTargets[0] == SHADER_RENDERTARGET_BACKBUFFER && m_hDepthTarget == SHADER_RENDERTARGET_DEPTHBUFFER;
	if ( sceneTarget && m_ScreenSpace.active && ( m_ScreenSpace.contactsEnabled || m_ScreenSpace.ssrCapture ||
	     m_ScreenSpace.constants.contactControl[3] != 0 ) && !PrepareScreenSpaceBinding( bindingInput ) )
		return;
	// Viewmodels draw through the front of the depth range (DepthRange( 0, DX12_VIEWMODEL_DEPTH_MAX ), viewrender.cpp).
	const bool viewModelDraw = m_nViewportCount > 0 && m_Viewports[0].m_flMaxZ <= 0.1f;
	if ( sceneTarget && !m_ScreenSpace.active && ( m_ActiveSnapshot.translucent || viewModelDraw ) )
		PrepareForwardScreenSpaceBinding( bindingInput, viewModelDraw );
	// Sky-clipped sun chart passes bind their sky map / constants (t4, b2 space 6) to every caster draw.
	if ( shadowPass && !m_pDevice->Lighting().PrepareShadowSkyClipDraw( bindingInput ) )
	{
		m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_RESIDENCY );
		return;
	}
	if ( !m_pDevice->Lighting().PrepareReceiverDraw( !shadowPass && ( ( psRecord && psRecord->lightingAbi ) || ( vsRecord && vsRecord->lightingAbi ) ), bindingInput, cheapAuxiliary ) )
		return;
	if ( bindingInput.lightingAbi && ( ( psRecord && psRecord->propVisibilityAbi ) || ( vsRecord && vsRecord->propVisibilityAbi ) ) &&
		!m_pDevice->Lighting().PrepareStaticPropDraw( meshToken, sunDraw, m_VsFloat[VERTEX_SHADER_MODEL], bindingInput ) )
		return;
	bindingInput.highresAbi = !shadowPass && psRecord && psRecord->highresAbi && psRecord->lightmapSamplerMask != 0;
	bindingInput.highresTable = {};
	bindingInput.highresConstants = bindingInput.highresFailure = 0;
	if ( !psRecord || !psRecord->pbrSpots )
		bindingInput.pbrSpotsTable.count = 0; // PrepareBindings binds the table only when count is set
	else if ( !m_pDevice->Lighting().PreparePbrSpots( bindingInput ) )
	{
		Warning( "ShaderAPIDX12: projected-light descriptors unavailable\n" );
		return;
	}
	if ( bindingInput.highresAbi &&
		!m_pDevice->Highres().PrepareDraw( psRecord->lightmapSamplerMask, m_Matrices[MATERIAL_MODEL].Base(),
		    { m_ActiveSnapshot.vertexShaderName.c_str(), m_ActiveSnapshot.pixelShaderName.c_str(), meshToken, uint32_t( firstIndex ), uint32_t( indexCount ) }, bindingInput ) )
	{
		Warning( "Highres draw rejected: vertex=%s pixel=%s samplerMask=0x%x shadow=%u motion=%u\n",
			m_ActiveSnapshot.vertexShaderName.c_str(), m_ActiveSnapshot.pixelShaderName.c_str(),
			psRecord->lightmapSamplerMask, unsigned(shadowPass), unsigned(motionActive) );
		return;
	}
	// A stage reflecting space 4 always has the lighting ABI (the validator requires the view block beside it). Missing probe
	// data binds the fallback pair inside PrepareProbeDraw; only residency failure rejects the draw.
	bindingInput.probeAbi = false;
	if ( !shadowPass && ( ( psRecord && psRecord->probeAbi ) || ( vsRecord && vsRecord->probeAbi ) ) && !m_pDevice->Highres().PrepareProbeDraw( bindingInput ) )
	{
		Warning( "Probe draw rejected: vertex=%s pixel=%s\n", m_ActiveSnapshot.vertexShaderName.c_str(), m_ActiveSnapshot.pixelShaderName.c_str() );
		return;
	}
	bindingInput.instanceTransforms = m_CasterEmit.active ? m_CasterEmit.transforms : m_PropInstances.transforms;
	{
		ZoneNamedN( ___tracy_scoped_zone, "DX12 PrepareBindings", DX12_DRAW_ZONES_ACTIVE );
		if ( !m_Pipeline.PrepareBindings( list, bindingInput ) )
		{
			if ( highresMap ) m_pDevice->Highres().DisableMap( "highres draw descriptor allocation failed" );
			else if ( shadowPass || bindingInput.lightingAbi ) m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_RESIDENCY );
			Warning( "ShaderAPIDX12: binding descriptors unavailable\n" );
			return;
		}
	}
	D3D12_PRIMITIVE_TOPOLOGY_TYPE topologyType = primitive == MATERIAL_POINTS ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT :
	    ( primitive == MATERIAL_LINES || primitive == MATERIAL_LINE_STRIP || primitive == MATERIAL_LINE_LOOP ) ?
	                                                                            D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE :
	                                                                            D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	D3D12_PRIMITIVE_TOPOLOGY iaTopology = primitive == MATERIAL_POINTS ? D3D_PRIMITIVE_TOPOLOGY_POINTLIST :
	    primitive == MATERIAL_LINES                                    ? D3D_PRIMITIVE_TOPOLOGY_LINELIST :
	    primitive == MATERIAL_LINE_STRIP                               ? D3D_PRIMITIVE_TOPOLOGY_LINESTRIP :
	    primitive == MATERIAL_TRIANGLE_STRIP                           ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP :
	                                                                     D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
	if ( hullShader )
	{
		topologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
		iaTopology = static_cast<D3D12_PRIMITIVE_TOPOLOGY>(
		    D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + hullShader->inputControlPoints - 1u );
	}
	const UINT instanceCount = bindings[0].repetitions;
	const int stencilReference = skyboxDraw ? kSkyboxStencilBit : ( gbufferStencil ? ( gbufferTargets ? kGBufferStencilBit : 0 ) : ( m_bStencilEnabled ? m_nStencilRef : m_ActiveSnapshot.stencilReference ) );
	RecordedPipelineDX12 *drawPipeline = nullptr;
	if ( memoHit )
	{
		++m_DrawStats.memoHits;
		drawPipeline = m_Pipeline.UseCachedPipeline( memoSlot->pipelineIndex, retireFence );
		pipelineBound = true;
	}
	else if ( vsRecord && ( psRecord || depthOnly ) )
	{
		ZoneNamedN( pipelineSetup, "DX12 PipelineSetup", DX12_DRAW_ZONES_ACTIVE );
		ShaderRecordDX12 *vs = vsRecord;
		// Opaque casters have no material pixel stage; a sky-clipped sun pass runs shadow_sky_clip_ps51 instead.
		ShaderRecordDX12 *ps = depthOnly ? m_pDevice->Lighting().ShadowSkyClipPixelShader() : psRecord;
		// D3D12 cannot pair DXBC and DXIL stages in one pipeline. Native shaders are DXIL; translated DX9 shaders and
		// the runtime-generated fixed-function stages are DXBC. A translated caster (spline ropes) therefore draws
		// depth-only without the sky clip.
		const auto isDxil = []( const ShaderRecordDX12 *record )
		{
			return record && record->dxil;
		};
		if ( extraStages && ( !isDxil( vs ) || ( !depthOnly && !isDxil( ps ) ) || ( !geometryShader && geometryCode.BytecodeLength && ClassifyShaderBytecodeDX12( geometryCode.pShaderBytecode, geometryCode.BytecodeLength ) != ShaderBytecodeKindDX12::Dxil ) ) )
		{
			static bool s_bReported = false;
			if ( !s_bReported )
			{
				s_bReported = true;
				Warning( "ShaderAPIDX12: extra graphics stages require native DXIL throughout the pipeline\n" );
			}
			return;
		}
		if ( ps && isDxil( vs ) != isDxil( ps ) )
		{
			if ( depthOnly )
				ps = nullptr;
			else
			{
				static bool s_bReported = false;
				if ( !s_bReported )
				{
					s_bReported = true;
					Warning( "ShaderAPIDX12: draw skipped, %s VS %s cannot pair with %s PS %s in one pipeline\n",
						isDxil( vs ) ? "DXIL" : "DXBC", m_ActiveSnapshot.vertexShaderName.c_str(),
						isDxil( ps ) ? "DXIL" : "DXBC", m_ActiveSnapshot.pixelShaderName.c_str() );
				}
				return;
			}
		}
		D3D12_INPUT_ELEMENT_DESC elements[MAX_VERTEX_INPUTS_DX12];
		if ( vs->inputSignature.Count() > static_cast<int>( ARRAYSIZE( elements ) ) )
			return;
		const D3D12_INPUT_ELEMENT_DESC *inputElements = elements;
		const UINT signatureCount = static_cast<UINT>( vs->inputSignature.Count() );
		const uint8_t streamFlags = meshStreamFlags;
		uint64_t policy = m_nUnusedVertexFields;
		for ( size_t i = 0; i < ARRAYSIZE( m_UnusedTextureCoordinates ); ++i )
			if ( m_UnusedTextureCoordinates[i] )
				policy |= uint64_t( 1 ) << ( 32 + i );
		uint64_t layoutKey = 0;
		UINT inputCount = signatureCount;
		InputLayoutCache &layoutCache = m_InputLayoutCaches[Mix32HashFunctor()( static_cast<uint32_t>( reinterpret_cast<uintptr_t>( vs ) >> 4 ) ^ static_cast<uint32_t>( vs->activeVariantKey ) ^ static_cast<uint32_t>( format ) ^ static_cast<uint32_t>( policy >> 32 ) ^ static_cast<uint32_t>( policy ) ^ ( uint32_t( streamFlags ) << 24 ) ^ ( instanceCount << 16 ) ) & ( ARRAYSIZE( m_InputLayoutCaches ) - 1 )];
		const bool cachedLayout = meshStreams && layoutCache.valid && layoutCache.shader == vs && layoutCache.variant == vs->activeVariantKey && layoutCache.policy == policy && layoutCache.format == format && layoutCache.instanceCount == instanceCount && layoutCache.streamFlags == streamFlags && layoutCache.count == signatureCount;
		if ( cachedLayout )
		{
			inputElements = layoutCache.elements;
			layoutKey = layoutCache.layoutKey;
			zeroInput = layoutCache.zeroInput;
		}
		else
		{
			layoutKey = 1469598103934665603ull;
			const auto hashLayout = [&]( uint64_t value )
			{
				layoutKey ^= value;
				layoutKey *= 1099511628211ull;
			};
			for ( int i = 0; i < vs->inputSignature.Count(); ++i )
			{
				const ShaderInputElementDX12 &required = vs->inputSignature[i];
				D3D12_INPUT_ELEMENT_DESC &element = elements[i];
				element.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
				element.InstanceDataStepRate = 0;
				element.SemanticName = required.semantic.Get();
				element.SemanticIndex = required.semanticIndex;
				const VertexInputDX12 *provided = nullptr;
				for ( uint32_t j = 0; j < sourceLayout.inputCount; ++j )
					if ( required.semanticIndex == sourceLayout.inputs[j].semanticIndex && !V_strcmp( required.semantic.Get(), sourceLayout.inputs[j].semantic ) )
					{
						provided = &sourceLayout.inputs[j];
						break;
					}
				const unsigned int field = required.semantic == "POSITION" ? VERTEX_POSITION : ( required.semantic == "NORMAL" ? VERTEX_NORMAL : ( required.semantic == "COLOR" ? ( required.semanticIndex == 0 ? VERTEX_COLOR : VERTEX_SPECULAR ) : ( required.semantic == "BLENDINDICES" ? VERTEX_BONE_INDEX : 0 ) ) );
				if ( ( field & m_nUnusedVertexFields ) || ( required.semantic == "TEXCOORD" && required.semanticIndex < ARRAYSIZE( m_UnusedTextureCoordinates ) && m_UnusedTextureCoordinates[required.semanticIndex] ) )
					provided = nullptr;
				if ( !V_stricmp( required.semantic.Get(), "SUNVISIBILITY" ) && required.semanticIndex == 0 )
				{
					// float2 IA conversion supplies z=0,w=1; the zero float4 fallback supplies w=0.
					element.Format = sunCoordinateInput ? DXGI_FORMAT_R32G32_FLOAT : required.format;
					element.InputSlot = sunCoordinateInput ? 17 : 16;
					element.AlignedByteOffset = 0;
					zeroInput = zeroInput || !sunCoordinateInput;
				}
				else if ( provided )
				{
					element.Format = provided->format;
					element.InputSlot = provided->inputSlot;
					element.AlignedByteOffset = provided->byteOffset;
					if ( !meshStreams && element.InputSlot > 0 && instanceCount > 1 )
					{
						element.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
						element.InstanceDataStepRate = bindings[element.InputSlot].repetitions;
					}
				}
				else
				{
					element.Format = required.format;
					element.InputSlot = 16;
					element.AlignedByteOffset = 0;
					zeroInput = true;
				}
				for ( const char *name = element.SemanticName; *name; ++name )
					hashLayout( static_cast<unsigned char>( *name ) );
				hashLayout( element.SemanticIndex );
				hashLayout( element.Format );
				hashLayout( element.InputSlot );
				hashLayout( element.AlignedByteOffset );
				hashLayout( element.InputSlotClass );
				hashLayout( element.InstanceDataStepRate );
			}
			if ( meshStreams )
			{
				layoutCache.shader = vs;
				layoutCache.variant = vs->activeVariantKey;
				layoutCache.policy = policy;
				layoutCache.format = format;
				layoutCache.instanceCount = instanceCount;
				layoutCache.streamFlags = streamFlags;
				layoutCache.count = signatureCount;
				layoutCache.layoutKey = layoutKey;
				layoutCache.zeroInput = zeroInput;
				memcpy( layoutCache.elements, elements, signatureCount * sizeof( elements[0] ) );
				layoutCache.valid = true;
			}
		}
		D3D12_INPUT_LAYOUT_DESC input{ inputElements, inputCount };
		PipelineKeyDX12 key{};
		key.lightingAbi = bindingInput.lightingAbi;
		key.highresAbi = bindingInput.highresAbi;
		key.gbuffer = gbufferTargets;
		key.nonEnvmapSsrPayload = nonEnvmapSsrPayload;
		key.relightPayload = ssrPayloadTargets && AdditiveRelightSnapshot();
		key.vs = vs->identity;
		key.ps = ps ? ps->identity : 0;
		key.vsVariant = vs->activeVariantKey;
		key.psVariant = ps ? ps->activeVariantKey : 0;
		key.gs = geometryIdentity;
		key.gsVariant = geometryVariant;
		key.hs = reinterpret_cast<uint64_t>( hullShader );
		key.ds = reinterpret_cast<uint64_t>( domainShader );
		key.input = layoutKey;
		key.topology = topologyType;
		key.color = target.colorFormat;
		memcpy( key.colorFormats, target.colorFormats, sizeof( key.colorFormats ) );
		key.colorCount = target.colorCount;
		key.depth = target.depthFormat;
		key.samples = target.sampleCount;
		key.sampleQuality = target.sampleQuality;
		key.blend = m_ActiveSnapshot.translucent || m_ActiveSnapshot.separateAlpha ? 1 : 0;
		key.blendSource = m_ActiveSnapshot.translucent ? m_ActiveSnapshot.blendSource : SHADER_BLEND_ONE;
		key.blendDestination = m_ActiveSnapshot.translucent ? m_ActiveSnapshot.blendDestination : SHADER_BLEND_ZERO;
		key.blendOperation = m_ActiveSnapshot.translucent ? m_ActiveSnapshot.blendOperation : SHADER_BLEND_OP_ADD;
		key.separateAlpha = m_ActiveSnapshot.separateAlpha;
		key.blendAlphaSource = m_ActiveSnapshot.blendAlphaSource;
		key.blendAlphaDestination = m_ActiveSnapshot.blendAlphaDestination;
		key.blendAlphaOperation = m_ActiveSnapshot.blendAlphaOperation;
		key.depthState = m_ActiveSnapshot.depthWrite ? 1 : 0;
		key.depthTest = m_bOverrideDepthEnable ? m_bOverrideDepthValue : m_ActiveSnapshot.depthTest;
		key.depthWrite = m_ActiveSnapshot.depthWrite && !prepassReadOnly;
		// The prepass resolved exactly which fragments of this surface are visible: EQUAL passes those and rejects, before
		// shading, the fragments in front of a farther surface seen through this draw's own cutout holes. Under <= those
		// would shade and discard, keeping every warp with a surviving leaf pixel running the full lighting.
		key.depthFunction = m_bForceDepthEquals || prepassReadOnly ? SHADER_DEPTHFUNC_EQUAL : m_ActiveSnapshot.depthFunction;
		const bool reverseDepth = !shadowPass && m_pShaderUtil && m_pShaderUtil->GetConfig().bReverseDepth;
		if ( reverseDepth )
		{
			switch ( key.depthFunction )
			{
			case SHADER_DEPTHFUNC_NEARER:
				key.depthFunction = SHADER_DEPTHFUNC_FARTHER;
				break;
			case SHADER_DEPTHFUNC_NEAREROREQUAL:
				key.depthFunction = SHADER_DEPTHFUNC_FARTHEROREQUAL;
				break;
			case SHADER_DEPTHFUNC_FARTHER:
				key.depthFunction = SHADER_DEPTHFUNC_NEARER;
				break;
			case SHADER_DEPTHFUNC_FARTHEROREQUAL:
				key.depthFunction = SHADER_DEPTHFUNC_NEAREROREQUAL;
				break;
			default:
				break;
			}
		}
		key.culling = m_ActiveSnapshot.culling && ( !m_bRasterOverride || m_RasterState.m_bCullEnable );
		key.frontCounterClockwise = m_CullMode == MATERIAL_CULLMODE_CW;
		key.wireframe = raster.fillMode == 2;
		key.scissor = m_bRasterOverride && m_RasterState.m_bScissorEnable;
		if ( !shadowPass )
		{
			static const MaterialSystem_Config_t defaultConfig;
			const MaterialSystem_Config_t &config = m_pShaderUtil ? m_pShaderUtil->GetConfig() : defaultConfig;
			const PolygonOffsetMode_t offset = m_ActiveSnapshot.polygonOffset != SHADER_POLYOFFSET_DISABLE ? m_ActiveSnapshot.polygonOffset : ( m_bRasterOverride && m_RasterState.m_bDepthBias ? SHADER_POLYOFFSET_DECAL : SHADER_POLYOFFSET_DISABLE );
			const float slope = offset == SHADER_POLYOFFSET_SHADOW_BIAS ? m_FastFloatParams[0] : ( offset == SHADER_POLYOFFSET_DECAL ? config.m_SlopeScaleDepthBias_Decal : config.m_SlopeScaleDepthBias_Normal );
			const float depth = offset == SHADER_POLYOFFSET_SHADOW_BIAS ? m_FastFloatParams[1] : ( offset == SHADER_POLYOFFSET_DECAL ? config.m_DepthBias_Decal : config.m_DepthBias_Normal );
			const float direction = reverseDepth ? -1.f : 1.f;
			// Ordinary D24 depth retains DX9's reciprocal decal/normal bias convention.
			const bool shadowBias = offset == SHADER_POLYOFFSET_SHADOW_BIAS;
			const float slopeFactor = slope != 0.f ? ( shadowBias ? slope : 1.f / slope ) : 0.f;
			const float depthFactor = depth != 0.f ? ( shadowBias ? depth : 1.f / depth ) : 0.f;
			key.slopeScaledDepthBias = direction * slopeFactor;
			key.depthBiasValue = static_cast<int>( clamp( roundf( direction * 16777216.f * depthFactor ), -16777216.f, 16777216.f ) );
		}
		if ( shadowPass )
		{
			// Double-sided: world brushes expose only player-visible faces (NODRAW tops on roofs/ledges), so the
			// light often sees nothing but back faces. Culling them lets the sun leak into covered interiors.
			key.culling = false;
			key.colorCount = 0;
			key.color = DXGI_FORMAT_UNKNOWN;
			memset( key.colorFormats, 0, sizeof( key.colorFormats ) );
			key.depth = DXGI_FORMAT_D32_FLOAT;
			key.samples = 1;
			key.sampleQuality = 0;
			key.depthTest = key.depthWrite = true;
			key.depthFunction = SHADER_DEPTHFUNC_NEAREROREQUAL;
			key.depthBiasValue = DX12_SHADOW_RASTER_DEPTH_BIAS;
			key.slopeScaledDepthBias = DX12_SHADOW_RASTER_SLOPE_BIAS;
		}
		key.colorWrites = m_bColorWriteOverride ? m_bColorWriteOverrideValue : m_ActiveSnapshot.colorWrites;
		key.alphaWrites = m_bAlphaWriteOverride ? m_bAlphaWriteOverrideValue : m_ActiveSnapshot.alphaWrites;
		key.alphaToCoverage = m_bAlphaToCoverage || m_ActiveSnapshot.alphaToCoverage;
		key.stencil = skyboxDraw || m_bStencilEnabled || m_ActiveSnapshot.stencil;
		key.raster = ( key.alphaToCoverage ? 1 : 0 ) | ( key.stencil ? 2 : 0 ) | ( m_ActiveSnapshot.alphaTest ? 4 : 0 );
		if ( shadowPass )
		{
			key.colorWrites = key.alphaWrites = key.alphaToCoverage = key.stencil = false;
			key.blend = 0;
			key.raster = m_ActiveSnapshot.alphaTest ? 4 : 0;
		}
		if ( skyboxDraw )
		{
			// Engine/material stencil changes cannot escape the main-view hidden-pixel mask.
			key.stencilFunction = STENCILCOMPARISONFUNCTION_EQUAL;
			key.stencilFail = key.stencilDepthFail = key.stencilPass = STENCILOPERATION_KEEP;
			key.stencilReadMask = kSkyboxStencilBit;
			key.stencilWriteMask = 0;
		}
		else if ( m_bStencilEnabled )
		{
			key.stencilFunction = m_StencilCompare;
			key.stencilFail = m_StencilFailOp;
			key.stencilDepthFail = m_StencilDepthFailOp;
			key.stencilPass = m_StencilPassOp;
			key.stencilReadMask = m_nStencilReadMask;
			key.stencilWriteMask = m_nStencilWriteMask;
		}
		else
		{
			key.stencilFunction = static_cast<uint32_t>( m_ActiveSnapshot.stencilFunction ) + 1;
			key.stencilFail = static_cast<uint32_t>( m_ActiveSnapshot.stencilFail ) + 1;
			key.stencilDepthFail = static_cast<uint32_t>( m_ActiveSnapshot.stencilDepthFail ) + 1;
			key.stencilPass = static_cast<uint32_t>( m_ActiveSnapshot.stencilPass ) + 1;
			key.stencilReadMask = m_ActiveSnapshot.stencilReadMask;
			key.stencilWriteMask = m_ActiveSnapshot.stencilWriteMask;
		}
		if ( motionActive )
		{
			key.depthState = 0;
			key.depthWrite = false;
			key.depthTest = true;
			key.depthFunction = reverseDepth ? SHADER_DEPTHFUNC_FARTHEROREQUAL : SHADER_DEPTHFUNC_NEAREROREQUAL;
			key.blend = 0;
			key.blendSource = SHADER_BLEND_ONE;
			key.blendDestination = SHADER_BLEND_ZERO;
			key.blendOperation = SHADER_BLEND_OP_ADD;
			key.separateAlpha = false;
			key.colorWrites = true;
			key.alphaWrites = true;
			key.alphaToCoverage = false;
			key.stencil = false;
			key.raster = 0;
			key.slopeScaledDepthBias = 0.f;
			key.depthBiasValue = reverseDepth ? -kMotionDepthBias : kMotionDepthBias;
		}
		if ( gbufferStencil )
		{
			key.gbufferPass = true;
			key.stencil = true;
			key.stencilFunction = STENCILCOMPARISONFUNCTION_ALWAYS;
			key.stencilFail = STENCILOPERATION_KEEP;
			key.stencilDepthFail = STENCILOPERATION_KEEP;
			key.stencilPass = STENCILOPERATION_REPLACE;
			key.stencilReadMask = 0;
			key.stencilWriteMask = kGBufferStencilBit;
			key.raster = ( key.alphaToCoverage ? 1 : 0 ) | 2 | ( m_ActiveSnapshot.alphaTest ? 4 : 0 );
		}
		if ( contactReplay )
		{
			// Evaluated after the depthOnly/null-PS rule above: the replay retains exactly the PS the ordinary draw retains and
			// only masks its colour output. Private stencil is a copy of the scene's; nothing writes it here.
			key.contactReplay = true;
			key.gbuffer = key.gbufferPass = false;
			key.colorCount = 1;
			key.colorWrites = key.alphaWrites = false;
			key.stencilWriteMask = 0;
		}
		if ( depthPrepass )
		{
			// Fixed-coverage draws retain the exact color VS with no PS. Alpha/A2C/clipped draws retain the
			// original PS too: its discard/coverage is authoritative, not a substitute depthwrite material.
			key.gbuffer = key.gbufferPass = false;
			key.colorWrites = key.alphaWrites = false;
			key.stencilWriteMask = 0;
		}
		RecordedPipelineDX12 *pso = nullptr;
		{
			ZoneNamedN( ___tracy_scoped_zone, "DX12 GetOrCreatePSO", DX12_DRAW_ZONES_ACTIVE );
			const GraphicsStagesDX12 stages{ vs->Bytecode(), ps ? ps->Bytecode() : D3D12_SHADER_BYTECODE{},
			    geometryCode, hullShader ? hullShader->bytecode : D3D12_SHADER_BYTECODE{},
			    domainShader ? domainShader->bytecode : D3D12_SHADER_BYTECODE{} };
			pso = m_Pipeline.CapturePipeline( key, stages, input, retireFence );
		}
		pipelineCreationFailed = !pso;
		if ( pso )
		{
			drawPipeline = pso;
			pipelineBound = true;
			if ( memoSlot )
			{
				memoSlot->signature = signature;
				memoSlot->vs = vsRecord;
				memoSlot->ps = psRecord;
				memoSlot->pipelineIndex = m_Pipeline.LastPipelineIndex();
				memoSlot->vsVariant = vsRecord->activeVariantKey;
				memoSlot->psVariant = psRecord ? psRecord->activeVariantKey : 0;
				memoSlot->depthOnly = depthOnly;
				memoSlot->generatedVS = generatedVS;
				memoSlot->generatedPS = generatedPS;
				memoSlot->zeroInput = zeroInput;
				memoSlot->geometryStage = geometryStage;
				memoSlot->epoch = m_nPipelineMemoEpoch;
				memoSlot->psoEpoch = m_Pipeline.PipelineEpoch();
			}
		}
	}
	if ( !pipelineBound && pipelineCreationFailed )
	{
		// The shaders exist; the driver refused this one PSO (the cache remembers the refusal until eviction). Only this
		// draw is lost: rejecting the map here would disconnect the player over one model's material combination.
		static unsigned refusedPipelines = 0;
		if ( refusedPipelines++ < 32 )
			Warning( "ShaderAPIDX12: draw skipped, pipeline refused for materialVS=%s (static %d, variant 0x%llx) materialPS=%s (static %d, variant 0x%llx) material=%s\n",
				m_ActiveSnapshot.vertexShaderName.c_str(), m_ActiveSnapshot.staticVertexIndex, static_cast<unsigned long long>( vsRecord->activeVariantKey ),
				m_ActiveSnapshot.pixelShaderName.c_str(), m_ActiveSnapshot.staticPixelIndex, static_cast<unsigned long long>( psRecord ? psRecord->activeVariantKey : 0 ),
				m_pBoundMaterial ? m_pBoundMaterial->GetName() : "<none>" );
		return;
	}
	if ( !pipelineBound )
	{
		// Enhanced maps lose only this draw; ordinary maps keep failing the shadow recording as before.
		if ( !highresMap && ( shadowPass || bindingInput.lightingAbi ) ) m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_SHADER_UNAVAILABLE );
		static unsigned invalidShaders = 0;
		if ( invalidShaders++ < 10 )
			Warning( "ShaderAPIDX12: shaders unavailable vs=%p ps=%p materialVS=%s materialPS=%s\n", reinterpret_cast<void *>( m_hBoundVS ), reinterpret_cast<void *>( m_hBoundPS ), m_ActiveSnapshot.vertexShaderName.c_str(), m_ActiveSnapshot.pixelShaderName.c_str() );
		return;
	}
	const DrawEmitDX12 emit{ indices, indexOffset, indexBytes, sunCoordinateInput ? sunCoordinates.values : nullptr, sunCoordinateBytes, iaTopology, drawPipeline,
		stencilReference, firstIndex, indexCount, m_PropInstances.instances ? m_PropInstances.instances : instanceCount, indexed, zeroInput, depthOnly, shadowPass, depthPrepass };
	ReplayRunDX12 &run = m_ReplayRun;
	if ( run.verifyPending )
	{
		// r_dx12_prop_replay_fast 2: ReplayRunDraw has just prepared this same draw from the run.
		run.verifyPending = false;
		uint64_t digest[ARRAYSIZE( run.verifyDigest )];
		DigestReplayBinding( bindingInput, drawPipeline, digest );
		for ( size_t i = 0; i < ARRAYSIZE( digest ); ++i )
			if ( digest[i] != run.verifyDigest[i] )
			{
				static const char *const groups[] = { "register banks", "native blocks", "model rows", "textures and samplers", "prop triangles", "lighting view tables", "probe and screen-space inputs", "pipeline" };
				if ( !m_DrawStats.replayRunMismatches++ )
					Warning( "ShaderAPIDX12 prop replay: a continued draw differs in its %s (material %s)\n", groups[i], m_pBoundMaterial ? m_pBoundMaterial->GetName() : "?" );
				break;
			}
	}
	const bool emitted = EmitDraw( bindings, emit );
	if ( emitted && m_CasterEmit.active )
	{
		m_CasterEmit.run = emit;
		m_CasterEmit.runReady = true;
	}
	if ( !emitted || !run.recording )
		return;
	// The next replayed prop of this pass and material may continue from this draw when every per-draw step between
	// here and it is one ReplayRunDraw repeats: native shaders reading the register banks as they are, the mesh memo's
	// pipeline, and the cubemaps as selected.
	bool cubeAsSelected = true;
	if ( modelCubeBlend )
		for ( unsigned i = 0; i < ARRAYSIZE( kCubeSlots ); ++i )
			cubeAsSelected = cubeAsSelected && blendedTextures[kCubeSlots[i]] == cubeHandles[i];
	run.valid = memoSlot && meshStreams && indexed && highresMap && !cheapAuxiliary && !generatedVS && !generatedPS &&
	    !geometryStage && !hullShader && !sunCoordinateInput && !motionActive &&
	    !contactReplay && !skyboxDraw && !shadowPass && !m_CasterEmit.active && !m_PropInstances.instances && !bindingInput.highresAbi && cubeAsSelected && !cubeViewModel && m_ActiveOcclusionQueries.IsEmpty() &&
	    vsRecord->legacyBytecode.IsEmpty() && !vsRecord->inlineConstantMask && !vsRecord->constantCounts[2] &&
	    ( !psRecord || ( psRecord->legacyBytecode.IsEmpty() && !psRecord->inlineConstantMask && !psRecord->constantCounts[2] ) );
	if ( !run.valid )
		return;
	run.vs = vsRecord;
	run.ps = psRecord;
	run.pass = depthPrepass ? 1 : AdditiveRelightSnapshot() ? 3 : 2;
	run.pipelineIndex = memoSlot->pipelineIndex;
	run.drawClipMask = drawClipMask;
	run.rasterFog = raster.fog;
	run.prepassReadOnly = prepassReadOnly;
	run.lightingAbi = bindingInput.lightingAbi;
	run.propVisibility = bindingInput.lightingAbi && ( ( psRecord && psRecord->propVisibilityAbi ) || vsRecord->propVisibilityAbi );
	run.probe = bindingInput.probeAbi;
	run.cubeWeights = cubeWeightData != nullptr;
	run.cubeSelect = cubeSelect;
	run.cubeBlend = modelCubeBlend;
	run.pixelSamplers = pixelSamplers;
	run.vertexSamplers = vertexSamplers;
	memcpy( run.textures, m_BoundTextures, sizeof( run.textures ) );
	memcpy( run.vertexTextures, m_VertexTextures, sizeof( run.vertexTextures ) );
	run.cubeOriginal = cubeOriginal;
	memcpy( run.cubeHandles, cubeHandles, sizeof( run.cubeHandles ) );
	run.cubeWeightOffset = cubeWeightData ? uint32_t( cubeWeightData - modelMaterial.bytes.Base() ) : 0;
	run.fence = retireFence;
	run.heapGeneration = m_Pipeline.ResourceHeapGeneration();
	run.memoEpoch = m_nPipelineMemoEpoch;
	run.psoEpoch = m_Pipeline.PipelineEpoch();
	run.textureEpoch = m_nTextureStateEpoch;
	run.resolveEpoch = m_nNamedResolveEpoch;
	run.emit = emit;
	run.sunDraw = sunDraw;
}

//-----------------------------------------------------------------------------
// Purpose: Binds the draw's vertex and index streams (uploading what is not on the GPU yet) and records the draw
//          with its resolved pipeline. False when a stream could not be uploaded: nothing was drawn.
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::EmitDraw( const VertexBindingDX12 ( &bindings )[16], const DrawEmitDX12 &emit )
{
	CCommandRecorderDX12 *list = m_pDevice->CommandList();
	const CPipelineCacheDX12::BindingInputDX12 &bindingInput = m_DrawBindingInput;
	const uint64_t retireFence = bindingInput.retireFence;
	CIndexBufferDX12 *const indices = emit.indices;
	const size_t indexOffset = emit.indexOffset, indexBytes = emit.indexBytes, sunCoordinateBytes = emit.sunBytes;
	const bool sunCoordinateInput = emit.sunValues != nullptr, zeroInput = emit.zeroInput, indexed = emit.indexed, depthOnly = emit.depthOnly, shadowPass = emit.shadowPass, depthPrepass = emit.depthPrepass;
	const D3D12_PRIMITIVE_TOPOLOGY iaTopology = emit.topology;
	RecordedPipelineDX12 *const drawPipeline = emit.pipeline;
	const int stencilReference = emit.stencilReference, firstIndex = emit.firstIndex, indexCount = emit.indexCount;
	const UINT instanceCount = emit.instanceCount;
	{
		ZoneNamedN( ___tracy_scoped_zone, "DX12 GeometryUploads", DX12_DRAW_ZONES_ACTIVE );
		// Engine-prefix gaps are zeroed independently of the two reserved backend streams.
		D3D12_VERTEX_BUFFER_VIEW vertexViews[18];
		UINT vertexViewCount = 0;
		for ( unsigned slot = 0; slot < ARRAYSIZE( bindings ); ++slot )
			if ( bindings[slot].buffer )
			{
				for ( UINT gap = vertexViewCount; gap < slot; ++gap )
					vertexViews[gap] = {};
				const VertexBindingDX12 &binding = bindings[slot];
				CVertexBufferDX12 &vertices = *binding.buffer;
				const size_t bytes = static_cast<size_t>( vertices.WrittenCount() ) * vertices.Stride();
				size_t swapCount = 0;
				const uint32_t *swaps = vertices.SwapOffsets( swapCount );
				D3D12_GPU_VIRTUAL_ADDRESS address = 0;
				if ( vertices.IsDynamic() )
				{
					ZoneNamedN( ___tracy_scoped_zone, "DX12 DynamicVertexUpload", DX12_DRAW_ZONES_ACTIVE );
					if ( !m_Pipeline.UploadDynamic( vertices, bytes, 16, retireFence, address, swaps, swapCount, vertices.Stride() ) )
						return false;
				}
				else if ( !m_Pipeline.EnsureGeometryBuffer( list, vertices, bytes, retireFence, address, swaps, swapCount, vertices.Stride() ) )
					return false;
				// firstVertex is the declared minimum index, not an additional base vertex.
				vertexViews[slot] = { address + binding.byteOffset, static_cast<UINT>( ( binding.firstVertex + binding.vertexCount ) * vertices.Stride() ), vertices.Stride() };
				vertexViewCount = slot + 1;
			}
		if ( zeroInput )
		{
			static constexpr uint32_t zero[4]{};
			D3D12_GPU_VIRTUAL_ADDRESS address = 0;
			if ( !m_Pipeline.UploadTransient( zero, sizeof( zero ), sizeof( zero ), 16, retireFence, address ) )
			{
				if ( sunCoordinateInput ) m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_RESIDENCY );
				return false;
			}
			vertexViews[16] = { address, sizeof( zero ), 0 };
		}
		if ( sunCoordinateInput )
		{
			D3D12_GPU_VIRTUAL_ADDRESS address = 0;
			if ( !m_Pipeline.UploadTransient( emit.sunValues, sunCoordinateBytes, sunCoordinateBytes, 16, retireFence, address ) )
			{
				m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_RESIDENCY );
				return false;
			}
			vertexViews[17] = { address, static_cast<UINT>( sunCoordinateBytes ), 2 * sizeof( float ) };
		}
		{
			ZoneNamedN( ___tracy_scoped_zone, "DX12 VertexBindings", DX12_DRAW_ZONES_ACTIVE );
			// Reserved slots are bound separately so a slot-17 override cannot erase a slot-16 fallback.
			m_Pipeline.BindInputAssembler( list, vertexViews, vertexViewCount, zeroInput ? &vertexViews[16] : nullptr, sunCoordinateInput ? &vertexViews[17] : nullptr, iaTopology, retireFence );
		}
	}
	{
		ZoneNamedN( ___tracy_scoped_zone, "DX12 IndexUploadAndDraw", DX12_DRAW_ZONES_ACTIVE );
		// Development: name every draw in a PIX capture (material | pixel shader | instances | indices), and with
		// -dx12breadcrumbs bracket it with GPU hang breadcrumbs carrying the same description plus its shader combos.
		static ConVarRef dx12_pix_draw_markers( "dx12_pix_draw_markers" );
		const bool bMarker = dx12_pix_draw_markers.IsValid() && dx12_pix_draw_markers.GetBool();
		uint32_t nBreadcrumb = 0;
		if ( bMarker || m_pDevice->GpuBreadcrumbsEnabled() )
		{
			char marker[320];
			V_snprintf( marker, sizeof( marker ), "%s | %s s%d d%d | %s | x%u | %u%s%s", m_pBoundMaterial ? m_pBoundMaterial->GetName() : "?",
				m_ActiveSnapshot.pixelShaderName.text, m_ActiveSnapshot.staticPixelIndex, m_nPixelShaderIndex, m_ActiveSnapshot.vertexShaderName.text,
				m_CasterEmit.active ? m_CasterEmit.instances : instanceCount, indexCount, shadowPass ? " shadow" : "", depthPrepass ? " prepass" : "" );
			if ( bMarker )
				m_pDevice->SetGpuPIXMarker( marker );
			nBreadcrumb = m_pDevice->GpuBreadcrumbBegin( marker );
		}
		if ( indexed )
		{
			D3D12_GPU_VIRTUAL_ADDRESS address = 0;
			if ( indices->IsDynamic() )
			{
				if ( !m_Pipeline.UploadDynamic( *indices, indexBytes, 4, retireFence, address ) )
					return false;
			}
			else if ( !m_Pipeline.EnsureIndexBuffer( list, *indices, indexBytes, retireFence, address ) )
				return false;
			const D3D12_INDEX_BUFFER_VIEW view{ address + indexOffset, static_cast<UINT>( indexBytes - indexOffset ), indices->IndexFormat() == MATERIAL_INDEX_FORMAT_32BIT ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT };
			m_Pipeline.BindIndexBuffer( list, &view, retireFence );
			m_pDevice->GpuReceiverDraw( !depthOnly && bindingInput.lightingAbi && bindingInput.lightingViewTable.count != 0 );
			m_Pipeline.InvalidateDirectPipeline();
			list->PipelineDraw( drawPipeline, stencilReference, true, indexCount, m_CasterEmit.active ? m_CasterEmit.instances : instanceCount, firstIndex );
		}
		else
		{
			m_Pipeline.BindIndexBuffer( list, nullptr, retireFence );
			m_pDevice->GpuReceiverDraw( !depthOnly && bindingInput.lightingAbi && bindingInput.lightingViewTable.count != 0 );
			m_Pipeline.InvalidateDirectPipeline();
			list->PipelineDraw( drawPipeline, stencilReference, false, indexCount, instanceCount, firstIndex );
		}
		m_pDevice->GpuBreadcrumbEnd( nBreadcrumb );
	}
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Points the binding input's native (space 1) constant slots at the engine blocks, rebuilt here when their
//          sources changed, and at the material blocks written through the bridge.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::AssignNativeBlocks( ShaderRecordDX12 *vsRecord, ShaderRecordDX12 *psRecord, bool geometryStage, bool motionActive, uint32_t drawClipMask, bool bRasterFog, bool depthPrepass )
{
	CPipelineCacheDX12::BindingInputDX12 &bindingInput = m_DrawBindingInput;
	const bool nativeVS = vsRecord && vsRecord->legacyBytecode.IsEmpty(), nativePS = psRecord && psRecord->legacyBytecode.IsEmpty();
	bindingInput.nativeStage[0] = nativeVS;
	bindingInput.nativeStage[1] = nativePS;
	bindingInput.rows = nullptr; bindingInput.rowsMask = bindingInput.rowsOffset = 0;
	// Keep the descriptor tables complete, but point unused slots to the
	// persistent zero CBV instead of uploading the last material's stale data.
	if ( !geometryStage )
	{
		if ( nativeVS && vsRecord->nativeReflectionReady )
			bindingInput.nativeCBufferMask[0] = vsRecord->nativeCBufferMask;
		if ( nativePS && psRecord->nativeReflectionReady )
			bindingInput.nativeCBufferMask[1] = psRecord->nativeCBufferMask;
	}
	memset( bindingInput.nativeData, 0, sizeof( bindingInput.nativeData ) );
	memset( bindingInput.nativeSizes, 0, sizeof( bindingInput.nativeSizes ) );
	memset( bindingInput.nativeCopyBytes, 0, sizeof( bindingInput.nativeCopyBytes ) );
	memset( bindingInput.nativeVersions, 0, sizeof( bindingInput.nativeVersions ) );
	if ( nativeVS )
	{
		ZoneNamedN( nativeEngine, "DX12 NativeVSEngine", DX12_DRAW_ZONES_ACTIVE );
		// Rebuilt only when a source register bank, the vertex extension (viewport/clip planes) or the clip mask changed.
		// cClipMask.y tells the vertex stage its outputs other than the position are not read (the depth prepass).
		const uint64_t engineInputs[5] = { m_ConstantVersions[0], m_ConstantVersions[1], m_ConstantVersions[2], m_ExtensionVersions[0], drawClipMask | ( depthPrepass ? uint64_t( 1 ) << 32 : 0 ) };
		if ( memcmp( m_NativeVSEngineInputs, engineInputs, sizeof( engineInputs ) ) )
		{
			dx12native::DX12VSEngine &e = m_NativeVSEngine;
			const auto copy = [&]( float *dst, unsigned reg, unsigned count )
			{
				memcpy( dst, m_VsFloat[reg], sizeof( float ) * 4 * count );
			};
			copy( e.cConstants0, VERTEX_SHADER_MATH_CONSTANTS0, 1 );
			copy( e.cConstants1, VERTEX_SHADER_MATH_CONSTANTS1, 1 );
			copy( e.cEyePosWaterZ, VERTEX_SHADER_CAMERA_POS, 1 );
			copy( e.cFlexScale, VERTEX_SHADER_FLEXSCALE, 1 );
			copy( e.cModelViewProj, VERTEX_SHADER_MODELVIEWPROJ, 4 );
			copy( e.cViewProj, VERTEX_SHADER_VIEWPROJ, 4 );
			copy( e.cModelViewProjZ, VERTEX_SHADER_MODELVIEWPROJ_THIRD_ROW, 1 );
			copy( e.cViewProjZ, VERTEX_SHADER_VIEWPROJ_THIRD_ROW, 1 );
			copy( e.cFogParams, VERTEX_SHADER_FOG_PARAMS, 1 );
			copy( e.cViewModel, VERTEX_SHADER_VIEWMODEL, 4 );
			copy( e.cAmbientCube[0], VERTEX_SHADER_AMBIENT_LIGHT, 6 );
			copy( e.cLightInfo[0].color, VERTEX_SHADER_LIGHTS, 20 );
			memcpy( e.cLightCount, m_VsInt[0], sizeof( e.cLightCount ) );
			for ( unsigned i = 0; i < 4; ++i )
				e.cLightEnabled[i] = m_VsBool[VERTEX_SHADER_LIGHT_ENABLE_BOOL_CONST + i] ? 1u : 0u;
			memcpy( e.cViewportScale, m_PreviousVertexExtension.viewportScale, sizeof( e.cViewportScale ) );
			memcpy( e.cClipPlanes, m_PreviousVertexExtension.clipPlanes, sizeof( e.cClipPlanes ) );
			e.cClipMask[0] = drawClipMask;
			e.cClipMask[1] = depthPrepass ? 1u : 0u;
			e.cClipMask[2] = e.cClipMask[3] = 0;
			memcpy( m_NativeVSEngineInputs, engineInputs, sizeof( m_NativeVSEngineInputs ) );
			++m_nNativeVSEngineVersion;
		}
		bindingInput.nativeData[0] = &m_NativeVSEngine;
		bindingInput.nativeSizes[0] = sizeof( m_NativeVSEngine );
		bindingInput.nativeVersions[0] = m_nNativeVSEngineVersion;
		// The native bone layout is the contiguous legacy register range. Only a write that
		// overlaps that range invalidates its upload; viewport/clip/light changes don't.
		static_assert( VERTEX_SHADER_MODEL + sizeof( dx12native::DX12VSBones ) / 16 <= ARRAYSIZE( m_VsFloat ), "bone rows" );
		bindingInput.nativeData[1] = m_VsFloat[VERTEX_SHADER_MODEL];
		bindingInput.nativeSizes[1] = sizeof( dx12native::DX12VSBones );
		// Without bone weights the vertex shader transforms by cModel[0] alone.
		if ( m_nBoneCount == 0 )
			bindingInput.nativeCopyBytes[1] = 12 * sizeof( float );
		bindingInput.nativeVersions[1] = m_nBoneRowsVersion;
		for ( unsigned slot = 0; slot < ARRAYSIZE( m_NativeVSBlocks ); ++slot )
			if ( m_NativeVSBlocks[slot].written )
			{
				bindingInput.nativeData[2 + slot] = m_NativeVSBlocks[slot].bytes.Base();
				bindingInput.nativeSizes[2 + slot] = m_NativeVSBlocks[slot].byteSize;
				bindingInput.nativeVersions[2 + slot] = m_NativeVSBlocks[slot].version;
			}
		if ( motionActive )
		{
			bindingInput.nativeData[7] = &m_MotionBlock;
			bindingInput.nativeSizes[7] = sizeof( m_MotionBlock );
			bindingInput.nativeVersions[7] = m_nMotionBlockVersion;
		}
	}
	if ( nativePS )
	{
		dx12native::DX12PSEngine &e = m_NativePSEngine;
		const float alphaTest[4] = { m_ActiveSnapshot.alphaTest ? 1.f : 0.f, static_cast<float>( m_ActiveSnapshot.alphaFunction ) + 1.f, m_PreviousPixelExtension.alphaReference, 0.f };
		const float rasterFog[4] = { m_PreviousPixelExtension.fogColor[0], m_PreviousPixelExtension.fogColor[1], m_PreviousPixelExtension.fogColor[2], bRasterFog ? 1.f : 0.f };
		const float rasterFogParams[4] = { m_PreviousPixelExtension.fogStart, m_PreviousPixelExtension.fogEnd, m_PreviousPixelExtension.fogDistanceInverse, m_PreviousPixelExtension.fogDensity };
		const float lightScale[4] = { m_ToneScale.x, m_ToneScale.y, m_ToneScale.z, m_flToneScaleGamma };
		const auto update = [&]( float *dst, const float *value, size_t bytes )
		{
			if ( memcmp( dst, value, bytes ) )
			{
				memcpy( dst, value, bytes );
				++m_nNativePSEngineVersion;
			}
		};
		update( e.cPixelFogParams, m_FogPixelParams, sizeof( e.cPixelFogParams ) );
		update( e.cLinearFogColor, m_FogPixelColor, sizeof( e.cLinearFogColor ) );
		update( e.cLightScale, lightScale, sizeof( lightScale ) );
		update( e.cAlphaTest, alphaTest, sizeof( alphaTest ) );
		update( e.cRasterFogColor, rasterFog, sizeof( rasterFog ) );
		update( e.cRasterFogParams, rasterFogParams, sizeof( rasterFogParams ) );
		bindingInput.nativeData[8] = &m_NativePSEngine;
		bindingInput.nativeSizes[8] = sizeof( m_NativePSEngine );
		bindingInput.nativeVersions[8] = m_nNativePSEngineVersion;
		for ( unsigned slot = 0; slot < ARRAYSIZE( m_NativePSBlocks ); ++slot )
			if ( m_NativePSBlocks[slot].written )
			{
				bindingInput.nativeData[9 + slot] = m_NativePSBlocks[slot].bytes.Base();
				bindingInput.nativeSizes[9 + slot] = m_NativePSBlocks[slot].byteSize;
				bindingInput.nativeVersions[9 + slot] = m_NativePSBlocks[slot].version;
				if ( !slot && m_NativePSBlocks[0].rows && ( bindingInput.nativeCBufferMask[1] & 2 ) )
				{
					const auto &block = m_NativePSBlocks[0];
					bindingInput.rows = block.rows.get(); bindingInput.rowsMask = block.rowsMask; bindingInput.rowsOffset = block.rowsOffset;
					m_pDevice->RetainModelRows( block.rows );
				}
			}
	}
	if ( nativeVS && vsRecord->gameRegisters )
	{
		bindingInput.nativeData[4] = m_VsFloat;
		bindingInput.nativeSizes[4] = sizeof( dx12native::DX12GameRegistersVS );
		bindingInput.nativeVersions[4] = ( uint64_t( 1 ) << 63 ) | m_ConstantVersions[0];
	}
	if ( nativePS && psRecord->gameRegisters )
	{
		bindingInput.nativeData[12] = m_PsFloat;
		bindingInput.nativeSizes[12] = sizeof( dx12native::DX12GameRegistersPS );
		bindingInput.nativeVersions[12] = ( uint64_t( 1 ) << 63 ) | m_ConstantVersions[3];
	}
	// Payload identity is per original key, not per projected shader record. The existing
	// engine upload ring reuses these bytes until the entry or submission fence changes.
	for ( unsigned stage = 0; stage < 2; ++stage )
	{
		const NamedShaderComboDX12 *combo = m_BoundNamedCombos[stage];
		const bool named = stage ? m_bBoundPixelShaderIsNamed : m_bBoundVertexShaderIsNamed;
		if ( motionActive || !named || !combo || !combo->folded || !( stage ? nativePS : nativeVS ) )
			continue;
		const unsigned slot = stage ? 10 : 3;
		bindingInput.nativeData[slot] = combo->projection.payload;
		bindingInput.nativeSizes[slot] = sizeof( dx12native::DX12ComboFold );
		// Separate from material-block versions at the same b-register.
		bindingInput.nativeVersions[slot] = ( uint64_t( 1 ) << 63 ) | combo->version;
	}
}

//-----------------------------------------------------------------------------
// Purpose: Issues a replayed prop draw from what DrawBuffers resolved for the replayed draw before it (ReplayRunDX12).
//          The caller changed nothing but the prop's own constant blocks, model matrix, lighting origin and geometry;
//          this repeats the steps of DrawBuffers that depend on those, in its order. False when the run cannot be
//          continued: the caller then draws through DrawBuffers. With `emit` false nothing is drawn and the bindings
//          are left hashed for that DrawBuffers call to compare with its own.
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::ReplayRunDraw( const VertexBindingDX12 ( &bindings )[16], CIndexBufferDX12 *indices, int firstIndex, int indexCount, uint64 meshToken, const CMeshDX12 *mesh, bool emit )
{
	ReplayRunDX12 &run = m_ReplayRun;
	CPipelineCacheDX12::BindingInputDX12 &input = m_DrawBindingInput;
	if ( !run.valid || !indices || firstIndex < 0 || indexCount <= 0 || run.fence != m_pDevice->NextFenceValue() || run.heapGeneration != m_Pipeline.ResourceHeapGeneration() ||
		run.memoEpoch != m_nPipelineMemoEpoch || run.psoEpoch != m_Pipeline.PipelineEpoch() || run.textureEpoch != m_nTextureStateEpoch || run.resolveEpoch != m_nNamedResolveEpoch ||
		m_PropPrepass.capturing || m_MotionPassState == MotionPassStateDX12::Suppressed || m_pDevice->Highres().Rejected() || m_pDevice->Lighting().PresentationBlocked() )
		return false;
	const size_t indexBytes = static_cast<size_t>( indices->WrittenCount() ) * indices->IndexSize();
	if ( indexBytes > UINT_MAX || !RangeFitsDX12( static_cast<uint32_t>( firstIndex ), static_cast<uint32_t>( indexCount ), indices->IndexSize(), indexBytes ) )
		return false;
	for ( const VertexBindingDX12 &binding : bindings )
		if ( binding.buffer )
		{
			const size_t stride = binding.buffer->Stride(), bytes = static_cast<size_t>( binding.buffer->WrittenCount() ) * stride;
			if ( !stride || !binding.vertexCount || binding.byteOffset > bytes || bytes > UINT_MAX || !RangeFitsDX12( binding.firstVertex, binding.vertexCount, stride, bytes - binding.byteOffset ) )
				return false;
		}
	CommitTransforms();
	CommitFogState();
	CommitVertexLighting();
	// The textures the run's shaders sample must be those its first draw had bound. The map cubemap slots of a model
	// are chosen per prop below; of those only the material's own cubemap is compared here.
	const uint32_t cubeSlots = run.cubeBlend ? ( 1u << 2 ) | ( 1u << 14 ) | ( 1u << 15 ) : 0u;
	for ( uint32_t sampled = run.pixelSamplers & ~cubeSlots; sampled; sampled &= sampled - 1 )
	{
		unsigned long slot = 0;
		_BitScanForward( &slot, sampled );
		if ( m_BoundTextures[slot] != run.textures[slot] )
			return false;
	}
	if ( ( run.vertexSamplers && memcmp( m_VertexTextures, run.vertexTextures, sizeof( run.vertexTextures ) ) ) ||
		( run.cubeBlend && ( m_PsFloat[4][0] != 0.0f ? m_BoundTextures[2] : 0 ) != run.cubeOriginal ) )
		return false;
	if ( run.cubeWeights )
	{
		// The prop's own map cubemaps must be the ones already bound; their weights go into its material block.
		float weights[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
		if ( run.cubeSelect )
		{
			ShaderAPITextureHandle_t handles[3] = { run.cubeOriginal, run.cubeOriginal, run.cubeOriginal };
			SelectMapCubemaps( run.cubeOriginal, m_LightingOrigin, handles, weights );
			if ( memcmp( handles, run.cubeHandles, sizeof( handles ) ) || ( weights[1] > 0.0f && !input.textures[14] ) || ( weights[2] > 0.0f && !input.textures[15] ) )
				return false;
		}
		NativeCBufferSlotDX12 &material = m_NativePSBlocks[0];
		unsigned char *stored = material.bytes.Base() + run.cubeWeightOffset;
		if ( memcmp( stored, weights, 3 * sizeof( float ) ) )
		{
			memcpy( stored, weights, 3 * sizeof( float ) );
			material.version = ++m_nNativePSVersion;
		}
	}
	if ( run.vs->translated.cpuFlexInput )
	{
		const float flexScale[4] = { bindings[2].buffer ? 1.f : 0.f, bindings[2].buffer && ( bindings[2].format & VERTEX_WRINKLE ) ? 1.f : 0.f, 0.f, 0.f };
		SetVertexShaderConstant( VERTEX_SHADER_FLEXSCALE, flexScale, 1 );
	}
	// Register banks: a native shader without inline constants reads them as they are, at their current versions.
	if ( run.ps && m_LegacyRowMask && ( run.ps->constantCounts[0] > 40 || run.ps->gameRegisters ) )
		MaterializeLegacyRows();
	for ( unsigned bank = 0; bank < 3; ++bank )
	{
		input.constantVersions[bank] = m_ConstantVersions[bank];
		if ( run.ps )
			input.constantVersions[3 + bank] = m_ConstantVersions[3 + bank];
	}
	AssignNativeBlocks( run.vs, run.ps, false, false, run.drawClipMask, run.rasterFog, run.pass == 1 );
	// Preparing the view tables may have moved on to the next descriptor heap: the tables kept from the run's first
	// draw are of the old one then.
	if ( !m_pDevice->Lighting().PrepareReceiverDraw( run.lightingAbi, input, false ) || run.heapGeneration != m_Pipeline.ResourceHeapGeneration() )
		return false;
	if ( run.propVisibility )
	{
		SunReceiverDrawDX12 &sunDraw = run.sunDraw;
		sunDraw.indices = indices;
		sunDraw.indexOffset = 0;
		sunDraw.firstIndex = firstIndex;
		sunDraw.indexCount = indexCount;
		sunDraw.diagnosticFlags &= DX12_PROP_DRAW_TRANSLUCENT | DX12_PROP_DRAW_ALPHA_TEST;
		if ( mesh )
			sunDraw.diagnosticFlags |= DX12_PROP_DRAW_AUXILIARY_KNOWN | ( mesh->ColorMesh() ? DX12_PROP_DRAW_COLOR_PRESENT : 0u ) |
				( mesh->FlexMesh() ? DX12_PROP_DRAW_FLEX_PRESENT : 0u ) | ( mesh->IsDynamic() ? DX12_PROP_DRAW_DYNAMIC_MESH : 0u );
		for ( unsigned slot = 0; slot < ARRAYSIZE( bindings ); ++slot )
		{
			sunDraw.streams[slot].buffer = bindings[slot].buffer;
			sunDraw.streams[slot].byteOffset = bindings[slot].byteOffset;
			sunDraw.streams[slot].firstVertex = bindings[slot].firstVertex;
			sunDraw.streams[slot].vertexCount = bindings[slot].vertexCount;
			sunDraw.streams[slot].repetitions = bindings[slot].repetitions;
		}
		if ( !m_pDevice->Lighting().PrepareStaticPropDraw( meshToken, sunDraw, m_VsFloat[VERTEX_SHADER_MODEL], input ) )
			return false;
	}
	if ( run.probe && !m_pDevice->Highres().PrepareProbeDraw( input ) )
		return false;
	input.texturesUnchanged = true;
	RecordedPipelineDX12 *pipeline = m_Pipeline.UseCachedPipeline( run.pipelineIndex, run.fence );
	if ( !emit )
	{
		DigestReplayBinding( input, pipeline, run.verifyDigest );
		run.verifyPending = true;
		return false;
	}
	if ( !m_Pipeline.PrepareBindings( m_pDevice->CommandList(), input ) )
		return false;
	DrawEmitDX12 draw = run.emit;
	draw.indices = indices;
	draw.indexOffset = 0;
	draw.indexBytes = indexBytes;
	draw.pipeline = pipeline;
	draw.firstIndex = firstIndex;
	draw.indexCount = indexCount;
	if ( !EmitDraw( bindings, draw ) )
		return true; // as in DrawBuffers the draw is lost: there is nothing to fall back to
	++m_nFrameDrawCount;
	++m_DrawStats.draws;
	++m_DrawStats.memoHits;
	++m_DrawStats.replayRunDraws;
	++m_DrawStats.passDraws[run.pass];
	m_DrawStats.passTriangles[run.pass] += draw.topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST ? indexCount / 3 : MAX( indexCount - 2, 0 );
	if ( run.pass == 1 )
		++( draw.depthOnly ? m_DrawStats.prepassNullPSDraws : m_DrawStats.prepassShadedDraws );
	if ( run.prepassReadOnly )
		++m_DrawStats.prepassReadOnlyDraws;
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Opens a shadow-caster batch scope (BatchBegin replay). Resolves the instanced depthwrite VS for every
//          dynamic index the captured draws can carry (COMPRESSED_VERTS + 2*SKINNING); false when any is unavailable.
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::BeginShadowCasterBatch()
{
	CasterBatchDX12 &batch = m_CasterBatch;
	batch.active = false;
	batch.groupCount = batch.instanceCount = batch.paletteCount = 0;
	batch.lastSnapshot = static_cast<StateSnapshot_t>( -1 );
	memset( batch.slots, 0, sizeof( batch.slots ) );
	for ( int dynamic = 0; dynamic < ARRAYSIZE( batch.instancedVS ); ++dynamic )
		if ( !( batch.instancedVS[dynamic] = ResolveNamedShader( "depthwrite_instanced_vs51", false, 0, dynamic ) ) )
			return false;
	batch.active = true;
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Defers one eligible caster draw: the exact cModel rows CommitTransforms wrote (cModel[0], or every loaded
//          bone when skinned), linked onto the group keyed by (mesh, index range, snapshot, VS dynamic index). Inside a
//          tagged caster the draw is also recorded for replay.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::CaptureShadowCaster( uint64 meshToken, const CMeshDX12 *mesh, const VertexBindingDX12 &stream0, CIndexBufferDX12 *indices, int firstIndex, int indexCount )
{
	const int vsDynamicIndex = m_nVertexShaderIndex & 3;
	COMPILE_TIME_ASSERT( kCasterPaletteBones == NUM_MODEL_TRANSFORMS );
	// The bones a non-batched draw would upload (CommitTransforms); the rest of the palette is never indexed.
	const int rowFloats = ( vsDynamicIndex & 2 ) ? clamp( MAX( m_nMaxBoneLoaded + 1, m_nMotionBoneRows ), 1, int( kCasterPaletteBones ) ) * 12 : 12;
	const float *rows = m_VsFloat[VERTEX_SHADER_MODEL];
	AddShadowCasterInstance( meshToken, mesh, stream0, indices, firstIndex, indexCount, m_hActiveSnapshotId, vsDynamicIndex, rows, rowFloats );
	if ( !m_TaggedCasters.active )
		return;
	TaggedCasterDrawDX12 &draw = m_TaggedCasters.draws[m_TaggedCasters.draws.AddToTail()];
	draw.meshToken = meshToken;
	draw.mesh = mesh;
	draw.stream0 = stream0;
	draw.indices = indices;
	draw.firstIndex = firstIndex;
	draw.indexCount = indexCount;
	draw.snapshot = m_hActiveSnapshotId;
	draw.vsDynamicIndex = vsDynamicIndex;
	draw.rowFirst = static_cast<uint32>( m_TaggedCasters.rows.Count() );
	draw.rowFloats = static_cast<uint32>( rowFloats );
	draw.retainedList = 0;
	m_TaggedCasters.rows.AddMultipleToTail( rowFloats, rows );
	++m_TaggedCasters.current.count;
}

//-----------------------------------------------------------------------------
// Purpose: Links one instance onto the group keyed by (mesh, index range, snapshot, VS dynamic index, sky-clip
//          exemption, alpha-tested texture and reference). Capacity overflow emits and keeps the scope open.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::AddShadowCasterInstance( uint64 meshToken, const CMeshDX12 *mesh, const VertexBindingDX12 &stream0, CIndexBufferDX12 *indices,
	int firstIndex, int indexCount, StateSnapshot_t snapshot, int vsDynamicIndex, const float *rows, int rowFloats, const CasterAlphaDX12 &alpha )
{
	CasterBatchDX12 &batch = m_CasterBatch;
	if ( batch.instanceCount == kCasterInstances )
		FlushShadowCasterBatch( false );
	const bool skyClipExempt = m_pDevice->Lighting().ShadowCasterSkyClipExempt();
	uint32_t alphaRefBits;
	memcpy( &alphaRefBits, &alpha.alphaRef, sizeof( alphaRefBits ) );
	const uint32_t hash = Mix32HashFunctor()( static_cast<uint32_t>( meshToken >> 4 ) ^ static_cast<uint32_t>( firstIndex ) * 0x9E3779B1u ^ static_cast<uint32_t>( indexCount ) * 0x85EBCA6Bu ^
		( static_cast<uint32_t>( snapshot ) << 1 ) ^ static_cast<uint32_t>( vsDynamicIndex ) ^ ( skyClipExempt ? 0xD1B54A35u : 0u ) ^
		static_cast<uint32_t>( alpha.texture ) * 0xC2B2AE35u ^ alphaRefBits );
	CasterGroupDX12 *group = nullptr;
	for ( ;; )
	{
		uint32_t slot = hash & ( kCasterGroupSlots - 1 );
		for ( ; batch.slots[slot]; slot = ( slot + 1 ) & ( kCasterGroupSlots - 1 ) )
		{
			CasterGroupDX12 &candidate = batch.groups[batch.slots[slot] - 1];
			if ( candidate.meshToken == meshToken && candidate.firstIndex == firstIndex && candidate.indexCount == indexCount && candidate.snapshot == snapshot && candidate.vsDynamicIndex == vsDynamicIndex && candidate.skyClipExempt == skyClipExempt &&
				candidate.alphaTemplate == alpha.alphaTemplate && candidate.alphaTexture == alpha.texture && candidate.alphaRef == alpha.alphaRef )
			{
				group = &candidate;
				break;
			}
		}
		if ( group )
			break;
		if ( batch.groupCount == kCasterGroups )
		{
			// Emits and clears the table; the probe repeats on the empty table.
			FlushShadowCasterBatch( false );
			continue;
		}
		group = &batch.groups[batch.groupCount];
		batch.slots[slot] = static_cast<uint16_t>( ++batch.groupCount );
		group->meshToken = meshToken;
		group->firstIndex = firstIndex;
		group->indexCount = indexCount;
		group->snapshot = snapshot;
		group->vsDynamicIndex = vsDynamicIndex;
		group->skyClipExempt = skyClipExempt;
		group->alphaTemplate = alpha.alphaTemplate;
		group->alphaTexture = alpha.texture;
		group->alphaRef = alpha.alphaRef;
		group->mesh = mesh;
		group->vertices = stream0.buffer;
		group->indices = indices;
		group->byteOffset = stream0.byteOffset;
		group->firstVertex = stream0.firstVertex;
		group->vertexCount = stream0.vertexCount;
		group->format = stream0.format;
		group->head = group->tail = 0xFFFF;
		group->count = 0;
		break;
	}
	const uint16_t instance = static_cast<uint16_t>( batch.instanceCount++ );
	if ( vsDynamicIndex & 2 )
	{
		if ( batch.palettes.Count() < int( ( batch.paletteCount + 1 ) * kCasterPaletteFloats ) )
			batch.palettes.SetCount( ( batch.paletteCount + 1 ) * kCasterPaletteFloats );
		memcpy( &batch.palettes[batch.paletteCount * kCasterPaletteFloats], rows, MIN( rowFloats, int( kCasterPaletteFloats ) ) * sizeof( float ) );
		batch.palette[instance] = static_cast<uint16_t>( batch.paletteCount++ );
	}
	else
		memcpy( batch.rows[instance], rows, sizeof( batch.rows[instance] ) );
	batch.next[instance] = 0xFFFF;
	if ( group->tail == 0xFFFF )
		group->head = instance;
	else
		batch.next[group->tail] = instance;
	group->tail = instance;
	++group->count;
}

//-----------------------------------------------------------------------------
// Purpose: Shadow caster reuse (BeginShadowCasterCapture packet). The first capture of a new frame drops the
//          recordings of the previous one.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::BeginTaggedCaster( uint64 key, int frame )
{
	TaggedCasterStateDX12 &tagged = m_TaggedCasters;
	if ( tagged.frame != frame )
	{
		tagged.frame = frame;
		tagged.casters.RemoveAll();
		tagged.draws.RemoveAll();
		tagged.rows.RemoveAll();
	}
	tagged.active = true;
	tagged.key = key;
	tagged.current = TaggedCasterDX12();
	tagged.current.first = static_cast<uint32>( tagged.draws.Count() );
}

bool CShaderAPIDX12::EndTaggedCaster()
{
	TaggedCasterStateDX12 &tagged = m_TaggedCasters;
	if ( !tagged.active )
		return false;
	tagged.active = false;
	tagged.casters[tagged.casters.Insert( tagged.key )] = tagged.current;
	return tagged.current.complete;
}

//-----------------------------------------------------------------------------
// Purpose: Adds a caster recorded earlier this frame to the open batch of the current chart, as the engine draw would
//          have: same meshes, ranges, snapshots and rows; the sky-clip exemption is the current one.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ReplayTaggedCaster( uint64 key )
{
	TaggedCasterStateDX12 &tagged = m_TaggedCasters;
	const UtlHashHandle_t handle = tagged.casters.Find( key );
	if ( handle == tagged.casters.InvalidHandle() || !tagged.casters[handle].complete || !m_CasterBatch.active )
	{
		++m_DrawStats.casterReplayMisses;
		return;
	}
	const TaggedCasterDX12 caster = tagged.casters[handle];
	for ( uint32 i = 0; i < caster.count; ++i )
	{
		const TaggedCasterDrawDX12 &draw = tagged.draws[caster.first + i];
		if ( draw.retainedList )
			DrawRetainedCaster( draw.retainedList, &tagged.rows[draw.rowFirst], draw.rowFloats / 12 );
		else
			AddShadowCasterInstance( draw.meshToken, draw.mesh, draw.stream0, draw.indices, draw.firstIndex, draw.indexCount, draw.snapshot,
				draw.vsDynamicIndex, &tagged.rows[draw.rowFirst], int( draw.rowFloats ) );
	}
	m_DrawStats.casterReplays += caster.count;
}

static ConVar r_dx12_caster_runs( "r_dx12_caster_runs", "1", FCVAR_NONE,
	"Batched shadow casters that resolve to the same pipeline and bindings are emitted back to back, the first resolved in full and the others with only their geometry and instance transforms. 0: every group resolved in full." );

//-----------------------------------------------------------------------------
// Purpose: Emits every captured group as one instanced draw: one transient upload each of the group-contiguous rigid
//          rows and skinned palettes, bound as the VS space-7 root SRV, then per run of groups (CasterRunKeyLess) an
//          ordinary DrawBuffers for the first with its snapshot re-activated, the instanced VS record bound and the
//          m_CasterEmit override supplying instance count + rows, and ContinueCasterRun for the rest. Caller-visible
//          shader state is restored afterwards. close=false keeps the scope open (capacity overflow inside capture).
//-----------------------------------------------------------------------------
void CShaderAPIDX12::FlushShadowCasterBatch( bool close )
{
	CasterBatchDX12 &batch = m_CasterBatch;
	if ( batch.instanceCount )
	{
		uint32_t rigid = 0, skinned = 0;
		if ( batch.paletteStaging.Count() < int( batch.paletteCount * kCasterPaletteFloats ) )
			batch.paletteStaging.SetCount( batch.paletteCount * kCasterPaletteFloats );
		for ( uint32_t g = 0; g < batch.groupCount; ++g )
		{
			CasterGroupDX12 &group = batch.groups[g];
			if ( group.vsDynamicIndex & 2 )
			{
				group.first = skinned;
				for ( uint16_t i = group.head; i != 0xFFFF; i = batch.next[i] )
					memcpy( &batch.paletteStaging[skinned++ * kCasterPaletteFloats], &batch.palettes[batch.palette[i] * kCasterPaletteFloats], kCasterPaletteFloats * sizeof( float ) );
			}
			else
			{
				group.first = rigid;
				for ( uint16_t i = group.head; i != 0xFFFF; i = batch.next[i] )
					memcpy( batch.staging[rigid++], batch.rows[i], sizeof( batch.rows[i] ) );
			}
		}
		const size_t rigidBytes = static_cast<size_t>( rigid ) * sizeof( batch.staging[0] );
		const size_t paletteBytes = kCasterPaletteFloats * sizeof( float ), skinnedBytes = static_cast<size_t>( skinned ) * paletteBytes;
		D3D12_GPU_VIRTUAL_ADDRESS rigidBase = 0, skinnedBase = 0;
		if ( ( rigid && !m_Pipeline.UploadTransient( batch.staging, rigidBytes, rigidBytes, D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT, m_pDevice->NextFenceValue(), rigidBase ) ) ||
			( skinned && !m_Pipeline.UploadTransient( batch.paletteStaging.Base(), skinnedBytes, skinnedBytes, D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT, m_pDevice->NextFenceValue(), skinnedBase ) ) )
		{
			m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_RESIDENCY );
		}
		else
		{
			const StateSnapshot_t savedSnapshot = m_hActiveSnapshotId;
			const VertexShaderHandle_t savedVS = m_hBoundVS;
			const bool savedNamed = m_bBoundVertexShaderIsNamed;
			NamedShaderComboDX12 *const savedCombo = m_BoundNamedCombos[0];
			const int savedVertexIndex = m_nVertexShaderIndex, savedPixelIndex = m_nPixelShaderIndex;
			const ShaderAPITextureHandle_t savedTexture = m_BoundTextures[0];
			bool alphaBound = false;
			const bool savedSkyClipExempt = m_pDevice->Lighting().ShadowCasterSkyClipExempt();
			m_CasterEmit.active = true;
			VertexBindingDX12 streams[16];
			// Groups that resolve to the same pipeline and bindings are emitted back to back (depth-only output does not
			// depend on draw order): the first of a run goes through DrawBuffers, the others only move the instance
			// transforms and the geometry.
			uint16_t order[kCasterGroups];
			for ( uint32_t g = 0; g < batch.groupCount; ++g )
				order[g] = static_cast<uint16_t>( g );
			std::sort( order, order + batch.groupCount, [&]( uint16_t a, uint16_t b ) { return CasterRunKeyLess( batch.groups[a], batch.groups[b] ); } );
			const CasterGroupDX12 *runFirst = nullptr;
			for ( uint32_t i = 0; i < batch.groupCount; ++i )
			{
				const CasterGroupDX12 &group = batch.groups[order[i]];
				m_CasterEmit.instances = group.count;
				m_CasterEmit.transforms = ( group.vsDynamicIndex & 2 ) ? skinnedBase + static_cast<D3D12_GPU_VIRTUAL_ADDRESS>( group.first ) * paletteBytes :
					rigidBase + static_cast<D3D12_GPU_VIRTUAL_ADDRESS>( group.first ) * sizeof( batch.staging[0] );
				streams[0] = { group.vertices, group.byteOffset, group.firstVertex, group.vertexCount, 1, group.format };
				if ( runFirst && r_dx12_caster_runs.GetBool() && !CasterRunKeyLess( *runFirst, group ) && ContinueCasterRun( streams, group ) )
				{
					++m_DrawStats.casterInstancedDraws;
					++m_DrawStats.casterRunDraws;
					continue;
				}
				runFirst = nullptr;
				m_CasterEmit.runReady = false;
				m_pDevice->Lighting().SetShadowCasterSkyClipExemptForDraw( group.skyClipExempt );
				BeginPass( group.snapshot );
				// An alpha-tested retained strip whose template or texture is gone is not drawn.
				if ( group.alphaTemplate >= 0 )
				{
					alphaBound = true;
					if ( !ApplyRetainedAlphaState( group ) )
						continue;
				}
				m_nVertexShaderIndex = group.vsDynamicIndex;
				m_hBoundVS = reinterpret_cast<VertexShaderHandle_t>( batch.instancedVS[group.vsDynamicIndex] );
				m_bBoundVertexShaderIsNamed = true;
				m_BoundNamedCombos[0] = nullptr;
				m_bNamedVertexShaderDirty = false;
				DrawBuffers( streams, group.indices, 0, MATERIAL_TRIANGLES, group.firstIndex, group.indexCount, true, group.meshToken, group.mesh );
				if ( m_CasterEmit.runReady )
					runFirst = &group;
				++m_DrawStats.casterInstancedDraws;
			}
			m_CasterEmit = {};
			if ( savedSnapshot >= 0 )
				BeginPass( savedSnapshot );
			m_hBoundVS = savedVS;
			m_bBoundVertexShaderIsNamed = savedNamed;
			m_BoundNamedCombos[0] = savedCombo;
			m_nVertexShaderIndex = savedVertexIndex;
			if ( alphaBound )
			{
				m_nPixelShaderIndex = savedPixelIndex;
				BindTexture( SHADER_SAMPLER0, savedTexture );
				m_bNamedPixelShaderDirty = true;
			}
			// The next ordinary draw re-resolves its named VS (same post-condition the Pass packet establishes).
			m_bNamedVertexShaderDirty = true;
			m_pDevice->Lighting().SetShadowCasterSkyClipExemptForDraw( savedSkyClipExempt );
		}
	}
	batch.groupCount = batch.instanceCount = batch.paletteCount = 0;
	batch.lastSnapshot = static_cast<StateSnapshot_t>( -1 );
	memset( batch.slots, 0, sizeof( batch.slots ) );
	if ( close )
		batch.active = false;
}

//-----------------------------------------------------------------------------
// Purpose: Orders caster groups so that the ones DrawBuffers resolves identically are adjacent: the snapshot, VS
//          variant and vertex layout fix the pipeline; the sky-clip exemption and alpha texture/reference the bindings.
//          Equal under this order: the same pipeline and bindings, only geometry and transforms differ.
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::CasterRunKeyLess( const CasterGroupDX12 &a, const CasterGroupDX12 &b )
{
	if ( a.snapshot != b.snapshot ) return a.snapshot < b.snapshot;
	if ( a.vsDynamicIndex != b.vsDynamicIndex ) return a.vsDynamicIndex < b.vsDynamicIndex;
	if ( a.format != b.format ) return a.format < b.format;
	if ( a.skyClipExempt != b.skyClipExempt ) return b.skyClipExempt;
	if ( a.alphaTemplate != b.alphaTemplate ) return a.alphaTemplate < b.alphaTemplate;
	if ( a.alphaTexture != b.alphaTexture ) return a.alphaTexture < b.alphaTexture;
	uint32_t ra, rb;
	memcpy( &ra, &a.alphaRef, sizeof( ra ) );
	memcpy( &rb, &b.alphaRef, sizeof( rb ) );
	return ra < rb;
}

//-----------------------------------------------------------------------------
// Purpose: Emits a group of the current run from what its first group's DrawBuffers resolved (m_CasterEmit.run and
//          the last bindings packet). False, with nothing recorded, when the group needs the full path.
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::ContinueCasterRun( const VertexBindingDX12 ( &streams )[16], const CasterGroupDX12 &group )
{
	CIndexBufferDX12 *indices = group.indices;
	const VertexBindingDX12 &vertices = streams[0];
	if ( !m_CasterEmit.runReady || !indices || !vertices.buffer || group.firstIndex < 0 || group.indexCount <= 0 )
		return false;
	const size_t indexBytes = static_cast<size_t>( indices->WrittenCount() ) * indices->IndexSize();
	const size_t stride = vertices.buffer->Stride(), vertexBytes = static_cast<size_t>( vertices.buffer->WrittenCount() ) * stride;
	if ( indexBytes > UINT_MAX || !RangeFitsDX12( static_cast<uint32_t>( group.firstIndex ), static_cast<uint32_t>( group.indexCount ), indices->IndexSize(), indexBytes ) ||
		!stride || !vertices.vertexCount || vertices.byteOffset > vertexBytes || vertexBytes > UINT_MAX ||
		!RangeFitsDX12( vertices.firstVertex, vertices.vertexCount, stride, vertexBytes - vertices.byteOffset ) )
		return false;
	if ( !m_Pipeline.RebindInstanceTransforms( m_pDevice->CommandList(), m_CasterEmit.transforms, m_pDevice->NextFenceValue() ) )
		return false;
	DrawEmitDX12 draw = m_CasterEmit.run;
	draw.indices = indices;
	draw.indexOffset = 0;
	draw.indexBytes = indexBytes;
	draw.firstIndex = group.firstIndex;
	draw.indexCount = group.indexCount;
	++m_nFrameDrawCount;
	++m_DrawStats.draws;
	EmitDraw( streams, draw ); // as in DrawBuffers, a draw whose geometry cannot be uploaded is lost
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Drops every cached pipeline, input layout and binding that references a destroyed shader record
//-----------------------------------------------------------------------------
void CShaderAPIDX12::RetireShaderPipelines( ShaderRecordDX12 *pRecord )
{
	if ( !pRecord )
		return;
	m_Pipeline.NotifyShaderDestroyed( pRecord->identity );
	for ( InputLayoutCache &layoutCache : m_InputLayoutCaches )
		if ( layoutCache.shader == pRecord )
			layoutCache.valid = false;
	++m_nPipelineMemoEpoch;
	if ( m_hBoundVS == reinterpret_cast<VertexShaderHandle_t>( pRecord ) )
	{
		m_hBoundVS = VERTEX_SHADER_HANDLE_INVALID;
		m_bBoundVertexShaderIsNamed = false;
	}
	if ( m_hBoundPS == reinterpret_cast<PixelShaderHandle_t>( pRecord ) )
	{
		m_hBoundPS = PIXEL_SHADER_HANDLE_INVALID;
		m_bBoundPixelShaderIsNamed = false;
	}
	if ( m_hBoundGS == reinterpret_cast<GeometryShaderHandle_t>( pRecord ) )
		m_hBoundGS = GEOMETRY_SHADER_HANDLE_INVALID;
}

//-----------------------------------------------------------------------------
// Purpose: Resets per-pass dynamic state (texture transforms, color, shade mode, shader indices)
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetDefaultState()
{
	// Material shaders call this inside a pass; the snapshot and bindings must survive.
	for ( int stage = 0; stage < 4; ++stage )
	{
		DisableTextureTransform( static_cast<TextureStage_t>( stage ) );
		MatrixMode( static_cast<MaterialMatrixMode_t>( MATERIAL_TEXTURE0 + stage ) );
		LoadIdentity();
	}
	MatrixMode( MATERIAL_MODEL );
	Color4ub( 255, 255, 255, 255 );
	ShadeMode( SHADER_SMOOTH );
	SetVertexShaderIndex();
	SetPixelShaderIndex();
	MarkUnusedVertexFields( 0, 0, nullptr );
}

//-----------------------------------------------------------------------------
// Viewports
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetViewports( int nCount, const ShaderViewport_t *pViewports )
{
	AUTO_LOCK( m_StateMutex );
	m_nViewportCount = MAX( 0, MIN( nCount, 16 ) );
	if ( pViewports && m_nViewportCount )
		memcpy( m_Viewports, pViewports, m_nViewportCount * sizeof( ShaderViewport_t ) );
}

int CShaderAPIDX12::GetViewports( ShaderViewport_t *pViewports, int nMax ) const
{
	const int nViewports = MIN( m_nViewportCount, MAX( 0, nMax ) );
	if ( pViewports && nViewports )
		memcpy( pViewports, m_Viewports, nViewports * sizeof( ShaderViewport_t ) );
	return nViewports;
}

double CShaderAPIDX12::CurrentTime() const
{
	return Plat_FloatTime();
}

//-----------------------------------------------------------------------------
// Scene queries forwarded to the shader utility / fog state
//-----------------------------------------------------------------------------
void CShaderAPIDX12::GetLightmapDimensions( int *w, int *h )
{
	if ( m_pShaderUtil )
		m_pShaderUtil->GetLightmapDimensions( w, h );
	else
	{
		if ( w )
			*w = 0;
		if ( h )
			*h = 0;
	}
}

MaterialFogMode_t CShaderAPIDX12::GetSceneFogMode()
{
	return m_FogMode;
}

void CShaderAPIDX12::GetSceneFogColor( unsigned char *rgb )
{
	if ( rgb )
	{
		rgb[0] = m_FogColor[0];
		rgb[1] = m_FogColor[1];
		rgb[2] = m_FogColor[2];
	}
}

//-----------------------------------------------------------------------------
// Purpose: Flags transforms or the fixed-function texture matrices dirty after a write to the current matrix
//-----------------------------------------------------------------------------
void CShaderAPIDX12::MatrixChanged()
{
	if ( m_MatrixMode == MATERIAL_VIEW || m_MatrixMode == MATERIAL_PROJECTION || m_MatrixMode >= MATERIAL_MODEL )
	{
		// Fog depends on the view only through the camera position; CommitTransforms flags that change.
		m_bTransformsDirty = true;
		if ( m_MatrixMode >= MATERIAL_MODEL )
			m_nMaxBoneLoaded = MAX( m_nMaxBoneLoaded, MIN( NUM_MODEL_TRANSFORMS - 1, int( m_MatrixMode ) - int( MATERIAL_MODEL ) ) );
	}
	if ( m_MatrixMode >= MATERIAL_TEXTURE0 && m_MatrixMode <= MATERIAL_TEXTURE7 )
	{
		++m_nFixedVSVersion;
		m_nTextureMatrixIdentityMask &= ~( 1u << ( m_MatrixMode - MATERIAL_TEXTURE0 ) );
	}
}

//-----------------------------------------------------------------------------
// Purpose: out = a*b for row-major VMatrix, accumulating each element in VMatrix::MatrixMul's k order.
//-----------------------------------------------------------------------------
static inline void MultiplyMatrixSSE( const VMatrix &a, const VMatrix &b, VMatrix &out )
{
	const __m128 b0 = _mm_loadu_ps( b[0] ), b1 = _mm_loadu_ps( b[1] ), b2 = _mm_loadu_ps( b[2] ), b3 = _mm_loadu_ps( b[3] );
	for ( int row = 0; row < 4; ++row )
	{
		__m128 sum = _mm_mul_ps( _mm_set1_ps( a[row][0] ), b0 );
		sum = _mm_add_ps( sum, _mm_mul_ps( _mm_set1_ps( a[row][1] ), b1 ) );
		sum = _mm_add_ps( sum, _mm_mul_ps( _mm_set1_ps( a[row][2] ), b2 ) );
		sum = _mm_add_ps( sum, _mm_mul_ps( _mm_set1_ps( a[row][3] ), b3 ) );
		_mm_storeu_ps( out[row], sum );
	}
}

//-----------------------------------------------------------------------------
// Purpose: Uploads the model/view/projection derived vertex constants when a matrix changed
//-----------------------------------------------------------------------------
void CShaderAPIDX12::CommitTransforms()
{
	if ( !m_bTransformsDirty )
		return;
	const VMatrix &view = m_Matrices[MATERIAL_VIEW], &projection = m_Matrices[MATERIAL_PROJECTION];
	const bool viewChanged = !m_bCachedTransformValid || memcmp( view.Base(), m_CachedTransformView.Base(), sizeof( float ) * 16 );
	if ( viewChanged || memcmp( projection.Base(), m_CachedTransformProjection.Base(), sizeof( float ) * 16 ) )
	{
		m_CachedViewProjection = projection * view;
		m_CachedTransformProjection = projection;
	}
	if ( viewChanged )
	{
		VMatrix cameraToWorld;
		m_bCachedCameraValid = MatrixInverseGeneral( view, cameraToWorld );
		if ( m_bCachedCameraValid )
			m_CachedCameraPosition.Init( cameraToWorld[0][3], cameraToWorld[1][3], cameraToWorld[2][3] );
		m_CachedTransformView = view;
		m_bCachedTransformValid = true;
	}
	const VMatrix &viewProjection = m_CachedViewProjection;
	VMatrix modelViewProjection, modelView;
	MultiplyMatrixSSE( viewProjection, m_Matrices[MATERIAL_MODEL], modelViewProjection );
	MultiplyMatrixSSE( view, m_Matrices[MATERIAL_MODEL], modelView );
	SetVertexShaderConstant( VERTEX_SHADER_MODELVIEWPROJ, modelViewProjection.Base(), 4 );
	SetVertexShaderConstant( VERTEX_SHADER_VIEWPROJ, viewProjection.Base(), 4 );
	SetVertexShaderConstant( VERTEX_SHADER_MODELVIEWPROJ_THIRD_ROW, modelViewProjection[2], 1 );
	SetVertexShaderConstant( VERTEX_SHADER_VIEWPROJ_THIRD_ROW, viewProjection[2], 1 );
	SetVertexShaderConstant( VERTEX_SHADER_VIEWMODEL, modelView.Base(), 4 );
	const int nBoneRows = MAX( m_nMaxBoneLoaded + 1, m_nMotionBoneRows );
	for ( int bone = 0; bone < nBoneRows; ++bone )
		SetVertexShaderConstant( VERTEX_SHADER_MODEL + bone * 3, m_Matrices[MATERIAL_MODEL + bone].Base(), 3 );
	if ( m_bCachedCameraValid )
	{
		if ( m_CameraPosition != m_CachedCameraPosition )
			m_bFogDirty = true;
		m_CameraPosition = m_CachedCameraPosition;
		const float camera[4] = { m_CameraPosition.x, m_CameraPosition.y, m_CameraPosition.z, m_flFogZ };
		SetVertexShaderConstant( VERTEX_SHADER_CAMERA_POS, camera, 1 );
	}
	m_nMaxBoneLoaded = 0;
	m_bTransformsDirty = false;
}

//-----------------------------------------------------------------------------
// Matrix stack
//-----------------------------------------------------------------------------
void CShaderAPIDX12::MatrixMode( MaterialMatrixMode_t mode )
{
	if ( mode >= MATERIAL_VIEW && mode <= MATERIAL_MODEL_MAX )
		m_MatrixMode = mode;
}

void CShaderAPIDX12::PushMatrix()
{
	m_MatrixStacks[m_MatrixMode].AddToTail( m_Matrices[m_MatrixMode] );
}

void CShaderAPIDX12::PopMatrix()
{
	CUtlVector<VMatrix> &stack = m_MatrixStacks[m_MatrixMode];
	if ( stack.Count() )
	{
		m_Matrices[m_MatrixMode] = stack.Tail();
		stack.RemoveMultipleFromTail( 1 );
		MatrixChanged();
	}
}

void CShaderAPIDX12::LoadMatrix( float *m )
{
	if ( !m )
		return;
	for ( int row = 0; row < 4; ++row )
		for ( int column = 0; column < 4; ++column )
			m_Matrices[m_MatrixMode][row][column] = m[column * 4 + row];
	MatrixChanged();
}

void CShaderAPIDX12::MultMatrix( float *m )
{
	if ( !m )
		return;
	VMatrix rhs;
	for ( int row = 0; row < 4; ++row )
		for ( int column = 0; column < 4; ++column )
			rhs[row][column] = m[column * 4 + row];
	m_Matrices[m_MatrixMode] = rhs * m_Matrices[m_MatrixMode];
	MatrixChanged();
}

void CShaderAPIDX12::MultMatrixLocal( float *m )
{
	if ( !m )
		return;
	VMatrix rhs;
	for ( int row = 0; row < 4; ++row )
		for ( int column = 0; column < 4; ++column )
			rhs[row][column] = m[column * 4 + row];
	m_Matrices[m_MatrixMode] = m_Matrices[m_MatrixMode] * rhs;
	MatrixChanged();
}

void CShaderAPIDX12::GetMatrix( MaterialMatrixMode_t mode, float *dst )
{
	if ( !dst || mode < MATERIAL_VIEW || mode > MATERIAL_MODEL_MAX )
		return;
	for ( int row = 0; row < 4; ++row )
		for ( int column = 0; column < 4; ++column )
			dst[row * 4 + column] = m_Matrices[mode][column][row];
}

void CShaderAPIDX12::LoadIdentity()
{
	// Texture matrices feed only the fixed-function VS version; SetDefaultState reloads them every pass.
	const bool texture = m_MatrixMode >= MATERIAL_TEXTURE0 && m_MatrixMode <= MATERIAL_TEXTURE7;
	const uint32_t bit = texture ? 1u << ( m_MatrixMode - MATERIAL_TEXTURE0 ) : 0u;
	if ( texture && ( m_nTextureMatrixIdentityMask & bit ) )
		return;
	m_Matrices[m_MatrixMode].Identity();
	MatrixChanged();
	m_nTextureMatrixIdentityMask |= bit;
}

void CShaderAPIDX12::LoadCameraToWorld()
{
	VMatrix inverse;
	if ( !MatrixInverseGeneral( m_Matrices[MATERIAL_VIEW], inverse ) )
		return;
	inverse[0][3] = inverse[1][3] = inverse[2][3] = 0;
	m_Matrices[m_MatrixMode] = inverse;
	MatrixChanged();
}

void CShaderAPIDX12::Ortho( double left, double top, double right, double bottom, double zNear, double zFar )
{
	VMatrix projection;
	MatrixBuildOrtho( projection, left, top, right, bottom, zNear, zFar );
	m_Matrices[m_MatrixMode] = m_Matrices[m_MatrixMode] * projection;
	MatrixChanged();
}

void CShaderAPIDX12::PerspectiveX( double fovx, double aspect, double zNear, double zFar )
{
	VMatrix projection;
	MatrixBuildPerspectiveX( projection, fovx, aspect, zNear, zFar );
	m_Matrices[m_MatrixMode] = m_Matrices[m_MatrixMode] * projection;
	MatrixChanged();
}

void CShaderAPIDX12::PickMatrix( int x, int y, int width, int height )
{
	if ( width <= 0 || height <= 0 || m_nViewportCount <= 0 )
		return;
	const ShaderViewport_t &viewport = m_Viewports[0];
	if ( viewport.m_nWidth <= 0 || viewport.m_nHeight <= 0 )
		return;
	VMatrix pick;
	pick.Identity();
	pick[0][0] = float( viewport.m_nWidth ) / width;
	pick[1][1] = float( viewport.m_nHeight ) / height;
	pick[0][3] = float( viewport.m_nWidth - 2 * ( x - viewport.m_nTopLeftX ) ) / width;
	pick[1][3] = float( viewport.m_nHeight - 2 * ( y - viewport.m_nTopLeftY ) ) / height;
	m_Matrices[m_MatrixMode] = m_Matrices[m_MatrixMode] * pick;
	MatrixChanged();
}

void CShaderAPIDX12::Rotate( float angle, float x, float y, float z )
{
	MatrixRotate( m_Matrices[m_MatrixMode], Vector( x, y, z ), angle );
	MatrixChanged();
}

void CShaderAPIDX12::Translate( float x, float y, float z )
{
	MatrixTranslate( m_Matrices[m_MatrixMode], Vector( x, y, z ) );
	MatrixChanged();
}

void CShaderAPIDX12::Scale( float x, float y, float z )
{
	VMatrix scale;
	MatrixBuildScale( scale, x, y, z );
	m_Matrices[m_MatrixMode] = m_Matrices[m_MatrixMode] * scale;
	MatrixChanged();
}

void CShaderAPIDX12::ScaleXY( float x, float y )
{
	Scale( x, y, 1.f );
}

//-----------------------------------------------------------------------------
// Fixed-function color
//-----------------------------------------------------------------------------
void CShaderAPIDX12::Color3f( float r, float g, float b )
{
	if ( m_Color.x != r || m_Color.y != g || m_Color.z != b || m_flColorAlpha != 1.f )
	{
		m_Color.Init( r, g, b );
		m_flColorAlpha = 1.f;
		++m_nFixedPSVersion;
	}
}

void CShaderAPIDX12::Color3fv( float const *pColor )
{
	if ( pColor )
		Color3f( pColor[0], pColor[1], pColor[2] );
}

void CShaderAPIDX12::Color4f( float r, float g, float b, float a )
{
	if ( m_Color.x != r || m_Color.y != g || m_Color.z != b || m_flColorAlpha != a )
	{
		m_Color.Init( r, g, b );
		m_flColorAlpha = a;
		++m_nFixedPSVersion;
	}
}

void CShaderAPIDX12::Color4fv( float const *pColor )
{
	if ( pColor )
		Color4f( pColor[0], pColor[1], pColor[2], pColor[3] );
}

void CShaderAPIDX12::Color3ub( unsigned char r, unsigned char g, unsigned char b )
{
	Color3f( r / 255.0f, g / 255.0f, b / 255.0f );
}

void CShaderAPIDX12::Color3ubv( unsigned char const *pColor )
{
	if ( pColor )
		Color3ub( pColor[0], pColor[1], pColor[2] );
}

void CShaderAPIDX12::Color4ub( unsigned char r, unsigned char g, unsigned char b, unsigned char a )
{
	Color4f( r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f );
}

void CShaderAPIDX12::Color4ubv( unsigned char const *pColor )
{
	if ( pColor )
		Color4ub( pColor[0], pColor[1], pColor[2], pColor[3] );
}

//-----------------------------------------------------------------------------
// Purpose: Stores a validated bridge write and mirrors it into the legacy register files immediately, so a legacy
//          record for the same logical name reads identical values with last-writer-wins ordering against direct
//          register writes (exactly as the DX9 material code's own SetPixel/VertexShaderConstant calls would).
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ApplyNativeCBufferWrite( const dx12native::NativeCBufferWriteDX12 &write, bool bPixel )
{
	NativeCBufferSlotDX12 &slot = bPixel ? m_NativePSBlocks[write.shaderRegister - 1] : m_NativeVSBlocks[write.shaderRegister - 2];
	const unsigned nFirstBank = bPixel ? 3 : 0;
	auto rows = bPixel && write.modelRowsOffsetPlusOne ? m_StagedRows : nullptr;
	if ( bPixel && !rows && m_LegacyRowMask )
		for ( uint32_t i=0; i<write.legacyMap->entryCount; ++i )
		{
			const auto &e = write.legacyMap->entries[i];
			if ( e.bank == dx12native::kLegacyFloat && e.reg < 47 && e.reg + e.elementCount > 40 ) { MaterializeLegacyRows(); break; }
		}
	const bool unchanged = slot.rows == rows && slot.rowsMask == write.modelRowsMask && slot.written && slot.byteSize == write.byteSize && slot.legacyMap == write.legacyMap &&
		slot.layoutHash == write.layoutHash && !memcmp( slot.bytes.Base(), write.data, write.byteSize );
	if ( unchanged && !memcmp( slot.mirrorVersions, m_ConstantVersions + nFirstBank, sizeof( slot.mirrorVersions ) ) )
		return;
	if ( !unchanged )
	{
		slot.bytes.SetCountNonDestructively( write.byteSize );
		memcpy( slot.bytes.Base(), write.data, write.byteSize );
		slot.version = bPixel ? ++m_nNativePSVersion : ++m_nNativeVSVersion;
	}
	if ( rows && ( m_LegacyRows != rows || m_LegacyRowMask != write.modelRowsMask ) ) ++m_ConstantVersions[3];
	if ( rows ) { m_LegacyRows = rows; m_LegacyRowMask = write.modelRowsMask; }
	slot.rows = std::move( rows ); slot.rowsOffset = write.modelRowsOffsetPlusOne ? write.modelRowsOffsetPlusOne-1 : 0;
	slot.rowsMask = write.modelRowsMask;
	slot.legacyMap = write.legacyMap;
	slot.layoutHash = write.layoutHash;
	slot.byteSize = write.byteSize;
	slot.written = true;
	bool bFloats = false, bInts = false, bBools = false;
	const unsigned char *pBytes = static_cast<const unsigned char *>( write.data );
	for ( uint32_t e = 0; e < write.legacyMap->entryCount; ++e )
	{
		const dx12native::NativeCBufferLegacyEntryDX12 &entry = write.legacyMap->entries[e];
		const size_t floatCount = bPixel ? ARRAYSIZE( m_PsFloat ) : ARRAYSIZE( m_VsFloat );
		const size_t runBytes = size_t( entry.elementCount ) * 16;
		if ( entry.bank == dx12native::kLegacyFloat && entry.elementBytes == 16 && entry.srcStride == 16 && !entry.component &&
			entry.reg + entry.elementCount <= floatCount && size_t( entry.byteOffset ) + runBytes <= write.byteSize )
		{
			float *dst = bPixel ? m_PsFloat[entry.reg] : m_VsFloat[entry.reg];
			if ( memcmp( dst, pBytes + entry.byteOffset, runBytes ) )
			{
				memcpy( dst, pBytes + entry.byteOffset, runBytes );
				bFloats = true;
				if ( !bPixel && entry.reg < VERTEX_SHADER_MODEL + sizeof( dx12native::DX12VSBones ) / 16 &&
					entry.reg + entry.elementCount > VERTEX_SHADER_MODEL ) ++m_nBoneRowsVersion;
			}
			continue;
		}
		for ( uint32_t n = 0; n < entry.elementCount; ++n )
		{
			const unsigned char *pSrc = pBytes + entry.byteOffset + size_t( n ) * entry.srcStride;
			const size_t nReg = size_t( entry.reg ) + n;
			if ( size_t( entry.byteOffset ) + size_t( n ) * entry.srcStride + entry.elementBytes > write.byteSize )
				break;
			if ( entry.bank == dx12native::kLegacyFloat && nReg < floatCount )
			{
				float( &dst )[4] = bPixel ? m_PsFloat[nReg] : m_VsFloat[nReg];
				const size_t nBytes = MIN( static_cast<size_t>( entry.elementBytes ), static_cast<size_t>( 16u - entry.component * 4u ) );
				if ( memcmp( dst + entry.component, pSrc, nBytes ) )
				{
					memcpy( dst + entry.component, pSrc, nBytes );
					bFloats = true;
					if ( !bPixel && nReg >= VERTEX_SHADER_MODEL && nReg < VERTEX_SHADER_MODEL + sizeof( dx12native::DX12VSBones ) / 16 )
						++m_nBoneRowsVersion;
				}
			}
			else if ( entry.bank == dx12native::kLegacyInt && nReg < ARRAYSIZE( m_VsInt ) )
			{
				int( &dst )[4] = bPixel ? m_PsInt[nReg] : m_VsInt[nReg];
				const size_t nBytes = MIN( static_cast<size_t>( entry.elementBytes ), static_cast<size_t>( 16u - entry.component * 4u ) );
				if ( memcmp( dst + entry.component, pSrc, nBytes ) )
				{
					memcpy( dst + entry.component, pSrc, nBytes );
					bInts = true;
				}
			}
			else if ( entry.bank == dx12native::kLegacyBool && nReg < ARRAYSIZE( m_VsBool ) )
			{
				uint32_t nValue;
				memcpy( &nValue, pSrc, 4 );
				bool &bDst = bPixel ? m_PsBool[nReg] : m_VsBool[nReg];
				if ( bDst != ( nValue != 0 ) )
				{
					bDst = nValue != 0;
					bBools = true;
				}
			}
		}
	}
	if ( bFloats )
		++m_ConstantVersions[nFirstBank];
	if ( bInts )
		++m_ConstantVersions[nFirstBank + 1];
	if ( bBools )
		++m_ConstantVersions[nFirstBank + 2];
	memcpy( slot.mirrorVersions, m_ConstantVersions + nFirstBank, sizeof( slot.mirrorVersions ) );
}

//-----------------------------------------------------------------------------
// Purpose: Writes float vertex registers, or applies a native cbuffer bridge write for the pointer register
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetVertexShaderConstant( int var, float const *values, int count, bool )
{
	ZoneNamedN( constants, "DX12 SetVertexConstants sampled", DX12_DRAW_ZONES_ACTIVE && ( m_nFrameCounter & 63 ) == 0 );
	if ( var == dx12native::kDX12NativeCBufferPointerVar )
	{
		const dx12native::NativeCBufferWriteDX12 *write = reinterpret_cast<const dx12native::NativeCBufferWriteDX12 *>( values );
		if ( !write || write->magic != dx12native::kDX12NativeCBufferWriteMagic || write->version != dx12native::kDX12NativeCBufferVersion || write->stage != dx12native::kStageVertex || write->registerSpace != 1 || write->shaderRegister < 2 || write->shaderRegister > 7 || !write->data || !write->legacyMap || write->byteSize == 0 || ( write->byteSize & 15 ) || write->byteSize > 65536 || write->legacyMap->layoutHash != write->layoutHash )
		{
			Warning( "ShaderAPIDX12: rejected native VS cbuffer write (magic/version/stage/space/register/size/data/map validation failed)\n" );
			return;
		}
		ApplyNativeCBufferWrite( *write, false );
		return;
	}
	if ( !values || var < 0 || count <= 0 )
		return;
	const int end = MIN( var + count, static_cast<int>( ARRAYSIZE( m_VsFloat ) ) );
	bool changed = false;
	for ( int r = var; r < end; ++r )
	{
		const __m128i incoming = _mm_loadu_si128( reinterpret_cast<const __m128i *>( values + ( r - var ) * 4 ) );
		__m128i *slot = reinterpret_cast<__m128i *>( m_VsFloat[r] );
		if ( _mm_movemask_epi8( _mm_cmpeq_epi32( incoming, _mm_loadu_si128( slot ) ) ) != 0xFFFF )
		{
			_mm_storeu_si128( slot, incoming );
			changed = true;
		}
	}
	if ( changed )
	{
		++m_ConstantVersions[0];
		if ( var < int( VERTEX_SHADER_MODEL + sizeof( dx12native::DX12VSBones ) / 16 ) && end > VERTEX_SHADER_MODEL )
			++m_nBoneRowsVersion;
	}
}

//-----------------------------------------------------------------------------
// Purpose: Writes float pixel registers, or applies a native cbuffer bridge write for the pointer register
//-----------------------------------------------------------------------------
void CShaderDynamicDX12::MaterializeLegacyRows()
{
	float rows[7][4]; m_LegacyRows->Read( rows[0] );
	for ( unsigned i=0; i<7; ++i ) if ( m_LegacyRowMask & (1u<<i) ) memcpy( m_PsFloat[40+i],rows[i],16 );
	m_LegacyRowMask = 0; m_LegacyRows.reset();
}

void CShaderAPIDX12::SetPixelShaderConstant( int var, float const *values, int count, bool )
{
	ZoneNamedN( constants, "DX12 SetPixelConstants sampled", DX12_DRAW_ZONES_ACTIVE && ( m_nFrameCounter & 63 ) == 0 );
	if ( var == dx12native::kModelRowsVar )
	{
		const auto &call = *reinterpret_cast<const dx12native::ModelRowsCall *>( values );
		if ( call.destination ) m_StagedRows->Read( call.destination );
		else
		{
			m_nStagedRowsLimit = call.limit;
			*call.live = m_pDevice->Lighting().CaptureModelRows( call.limit, m_StagedRows );
		}
		return;
	}
	if ( var == dx12native::kDX12NativeCBufferPointerVar )
	{
		const dx12native::NativeCBufferWriteDX12 *write = reinterpret_cast<const dx12native::NativeCBufferWriteDX12 *>( values );
		if ( !write || write->magic != dx12native::kDX12NativeCBufferWriteMagic || write->version != dx12native::kDX12NativeCBufferVersion || write->stage != dx12native::kStagePixel || write->registerSpace != 1 || write->shaderRegister < 1 || write->shaderRegister > 7 || !write->data || !write->legacyMap || write->byteSize == 0 || ( write->byteSize & 15 ) || write->byteSize > 65536 || write->legacyMap->layoutHash != write->layoutHash ||
			( write->modelRowsOffsetPlusOne && ( write->shaderRegister != 1 || !m_StagedRows || write->modelRowsMask > 127u || write->byteSize < 112 || write->modelRowsOffsetPlusOne-1 > write->byteSize-112 ) ) )
		{
			Warning( "ShaderAPIDX12: rejected native PS cbuffer write (magic/version/stage/space/register/size/data/map validation failed)\n" );
			return;
		}
		ApplyNativeCBufferWrite( *write, true );
		return;
	}
	if ( !values || var < 0 || count <= 0 )
		return;
	const int end = MIN( var + count, static_cast<int>( ARRAYSIZE( m_PsFloat ) ) );
	const uint32_t oldMask = m_LegacyRowMask;
	if ( oldMask ) for ( int r=MAX(var,40); r<MIN(end,47); ++r ) m_LegacyRowMask &= ~(1u<<(r-40));
	if ( oldMask && !m_LegacyRowMask ) m_LegacyRows.reset();
	bool changed = oldMask != m_LegacyRowMask;
	for ( int r = var; r < end; ++r )
	{
		const __m128i incoming = _mm_loadu_si128( reinterpret_cast<const __m128i *>( values + ( r - var ) * 4 ) );
		__m128i *slot = reinterpret_cast<__m128i *>( m_PsFloat[r] );
		if ( _mm_movemask_epi8( _mm_cmpeq_epi32( incoming, _mm_loadu_si128( slot ) ) ) != 0xFFFF )
		{
			_mm_storeu_si128( slot, incoming );
			changed = true;
		}
	}
	if ( changed )
		++m_ConstantVersions[3];
}

//-----------------------------------------------------------------------------
// Purpose: Restores the dynamic state of a freshly created shader API
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ResetNativeState()
{
	m_ShadowState = Snapshot{};
	m_ActiveSnapshot = Snapshot{};
	m_hBoundVS = VERTEX_SHADER_HANDLE_INVALID;
	m_hBoundGS = GEOMETRY_SHADER_HANDLE_INVALID;
	m_hBoundPS = PIXEL_SHADER_HANDLE_INVALID;
	m_BoundNamedCombos[0] = m_BoundNamedCombos[1] = nullptr;
	m_hActiveSnapshotId = static_cast<StateSnapshot_t>( -1 );
	m_CasterBatch.active = false;
	m_CasterBatch.groupCount = m_CasterBatch.instanceCount = 0;
	m_CasterEmit = {};
	m_bSkyboxPass = false;
	m_bDepthPrepass = false;
	m_bForceDepthEquals = m_bOverrideDepthEnable = false;
	m_bOverrideDepthValue = true;
	m_ShadeMode = SHADER_SMOOTH;
	for ( int stage = 0; stage < static_cast<int>( ARRAYSIZE( m_TextureTransformEnabled ) ); ++stage )
	{
		m_TextureTransformEnabled[stage] = false;
		m_TextureTransformProjected[stage] = false;
		m_TextureTransformDimension[stage] = 2;
	}
	m_Color.Init( 1.f, 1.f, 1.f );
	m_flColorAlpha = 1.f;
	++m_nFixedPSVersion;
	++m_nFixedVSVersion;
	m_bNamedVertexShaderDirty = m_bNamedPixelShaderDirty = false;
	m_bBoundVertexShaderIsNamed = m_bBoundPixelShaderIsNamed = false;
	memset( m_BoundTextures, 0, sizeof( m_BoundTextures ) );
	memset( m_VertexTextures, 0, sizeof( m_VertexTextures ) );
	m_pBoundMaterial = nullptr;
	m_pBoundMaterialPage = nullptr;
	for ( VertexBindingDX12 &binding : m_BoundVertexBuffers )
		binding = VertexBindingDX12{};
	m_pBoundIndexBuffer = nullptr;
	m_nBoundIndexOffset = 0;
	m_nUnusedVertexFields = 0;
	memset( m_UnusedTextureCoordinates, 0, sizeof( m_UnusedTextureCoordinates ) );
	m_nVertexShaderIndex = -1;
	m_nPixelShaderIndex = 0;
	m_RasterState = ShaderRasterState_t{};
	m_bRasterOverride = false;
	m_CullMode = MATERIAL_CULLMODE_CCW;
	m_bStencilEnabled = false;
	m_nStencilRef = 0;
	m_nStencilReadMask = kGameStencilMask;
	m_nStencilWriteMask = kGameStencilMask;
	m_StencilCompare = STENCILCOMPARISONFUNCTION_ALWAYS;
	m_StencilPassOp = STENCILOPERATION_KEEP;
	m_StencilFailOp = STENCILOPERATION_KEEP;
	m_StencilDepthFailOp = STENCILOPERATION_KEEP;
	m_bAlphaToCoverage = false;
	m_bColorWriteOverride = false;
	m_bAlphaWriteOverride = false;
	m_FastIntParams[4] = 0;
	const float mathConstants0[4] = { 0.f, 1.f, 2.f, .5f };
	const float mathConstants1[4] = { 1.f / GAMMA, OVERBRIGHT, 1.f / 3.f, OO_OVERBRIGHT };
	memcpy( m_VsFloat[VERTEX_SHADER_MATH_CONSTANTS0], mathConstants0, sizeof( mathConstants0 ) );
	memcpy( m_VsFloat[VERTEX_SHADER_MATH_CONSTANTS1], mathConstants1, sizeof( mathConstants1 ) );
	++m_ConstantVersions[0];
	m_bTransformsDirty = true;
	m_bFogDirty = true;
	m_nPixelFogRegister = -1;
	SetToneMappingScaleLinear( m_ToneScale );
	SetDefaultState();
}

//-----------------------------------------------------------------------------
// Purpose: Lighting/camera queries used by shaders while building their dynamic state
//-----------------------------------------------------------------------------
void CShaderAPIDX12::GetWorldSpaceCameraPosition( float *pPos ) const
{
	if ( pPos )
		memcpy( pPos, &m_CameraPosition, sizeof( float ) * 3 );
}

int CShaderAPIDX12::GetCurrentNumBones( void ) const
{
	return m_nBoneCount;
}

//-----------------------------------------------------------------------------
// Purpose: SortLocalLights order: spot lights first, then point, then directional
//-----------------------------------------------------------------------------
static inline int LightSortRankDX12( LightType_t type )
{
	return type == MATERIAL_LIGHT_SPOT ? 0 : ( type == MATERIAL_LIGHT_POINT ? 1 : 2 );
}

//-----------------------------------------------------------------------------
// Purpose: DX9 vertex-lit light combo index for the current lights (at most two local lights)
//-----------------------------------------------------------------------------
int CShaderAPIDX12::GetCurrentLightCombo() const
{
	LightState_t state{};
	GetDX9LightState( &state );
	if ( !state.m_nNumLights && !state.m_bAmbientLight )
		return state.m_bStaticLightVertex ? 1 : 0;
	if ( state.m_nNumLights > 2 )
	{
		Warning( "ShaderAPIDX12: legacy lighting combos support at most two local lights\n" );
		return 0;
	}
	int indices[4] = {};
	SortLocalLights( indices );
	const int first = state.m_nNumLights ? LightSortRankDX12( m_Lights[indices[0]].m_Type ) : -1;
	const int second = state.m_nNumLights > 1 ? LightSortRankDX12( m_Lights[indices[1]].m_Type ) : -1;
	static constexpr int combinations[10][2] = { { -1, -1 }, { 0, -1 }, { 1, -1 }, { 2, -1 }, { 0, 0 }, { 0, 1 }, { 0, 2 }, { 1, 1 }, { 1, 2 }, { 2, 2 } };
	for ( int i = 0; i < 10; ++i )
		if ( combinations[i][0] == first && combinations[i][1] == second )
			return i + 2 + ( state.m_bStaticLightVertex ? 10 : 0 );
	return 0;
}

MaterialFogMode_t CShaderAPIDX12::GetCurrentFogType( void ) const
{
	return m_FogMode;
}

//-----------------------------------------------------------------------------
// Purpose: Fixed-function texture transform and bump-matrix state (stages 0-7)
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetTextureTransformDimension( TextureStage_t stage, int dimension, bool projected )
{
	if ( stage < 0 || stage >= 8 )
		return;
	dimension = clamp( dimension, 1, 4 );
	if ( m_TextureTransformEnabled[stage] && m_TextureTransformDimension[stage] == dimension && m_TextureTransformProjected[stage] == projected )
		return;
	m_TextureTransformEnabled[stage] = true;
	m_TextureTransformDimension[stage] = dimension;
	m_TextureTransformProjected[stage] = projected;
	++m_nFixedVSVersion;
}

void CShaderAPIDX12::DisableTextureTransform( TextureStage_t stage )
{
	if ( stage >= 0 && stage < 8 && m_TextureTransformEnabled[stage] )
	{
		m_TextureTransformEnabled[stage] = false;
		++m_nFixedVSVersion;
	}
}

//-----------------------------------------------------------------------------
// Purpose: Assigns one float4 register value
//-----------------------------------------------------------------------------
static inline void SetFloat4DX12( float ( &dst )[4], float x, float y, float z, float w )
{
	dst[0] = x;
	dst[1] = y;
	dst[2] = z;
	dst[3] = w;
}

void CShaderAPIDX12::SetBumpEnvMatrix( TextureStage_t stage, float m00, float m01, float m10, float m11 )
{
	if ( stage >= 0 && stage < 8 )
	{
		SetFloat4DX12( m_BumpMatrices[stage], m00, m01, m10, m11 );
		m_bBumpExtensionDirty = true;
	}
}

//-----------------------------------------------------------------------------
// Purpose: Named shaders resolve lazily at draw time; an index change only marks them dirty
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetVertexShaderIndex( int index )
{
	if ( m_ActiveSnapshot.vertexShaderName.empty() )
		m_bNamedVertexShaderDirty = false;
	else
		m_bNamedVertexShaderDirty |= m_nVertexShaderIndex != index || !m_bBoundVertexShaderIsNamed;
	m_nVertexShaderIndex = index;
}

void CShaderAPIDX12::SetPixelShaderIndex( int index )
{
	if ( m_ActiveSnapshot.pixelShaderName.empty() )
		m_bNamedPixelShaderDirty = false;
	else
		m_bNamedPixelShaderDirty |= m_nPixelShaderIndex != index || !m_bBoundPixelShaderIsNamed;
	m_nPixelShaderIndex = index;
}

//-----------------------------------------------------------------------------
// Purpose: Device and light queries
//-----------------------------------------------------------------------------
void CShaderAPIDX12::GetBackBufferDimensions( int &width, int &height ) const
{
	if ( m_pDevice )
		m_pDevice->GetBackBufferDimensions( width, height );
	else
	{
		width = height = 0;
	}
}

int CShaderAPIDX12::GetMaxLights( void ) const
{
	return 4;
}

const LightDesc_t &CShaderAPIDX12::GetLight( int lightNum ) const
{
	static const LightDesc_t disabled{};
	return lightNum >= 0 && lightNum < static_cast<int>( ARRAYSIZE( m_Lights ) ) ? m_Lights[lightNum] : disabled;
}

bool CShaderAPIDX12::ShouldUsePixelFog() const
{
	return m_FogMode == MATERIAL_FOG_LINEAR_BELOW_FOG_Z ||
	    ( m_FogMode == MATERIAL_FOG_LINEAR && ( !m_pPixelFogConVar || m_pPixelFogConVar->GetBool() ) );
}

//-----------------------------------------------------------------------------
// Purpose: Recomputes fog constants when an input changed and re-issues the fog register writes
//-----------------------------------------------------------------------------
void CShaderAPIDX12::CommitFogState()
{
	const bool pixelFog = ShouldUsePixelFog(), srgbWrite = EffectiveSRGBWrite();
	const HDRType_t hdr = g_pHardwareConfigDX12 ? g_pHardwareConfigDX12->GetHDRType() : HDR_TYPE_NONE;
	if ( !m_bFogDirty && pixelFog == m_bLastPixelFog && srgbWrite == m_bLastFogSRGBWrite && hdr == m_nLastFogHDR )
		return;
	m_bLastPixelFog = pixelFog;
	m_bLastFogSRGBWrite = srgbWrite;
	m_nLastFogHDR = hdr;
	m_bFogDirty = false;
	FogInputsDX12 inputs;
	memset( &inputs, 0, sizeof( inputs ) );
	inputs.start = m_flFogStart;
	inputs.end = m_flFogEnd;
	inputs.z = m_flFogZ;
	inputs.density = m_flFogMaxDensity;
	inputs.camera[0] = m_CameraPosition.x;
	inputs.camera[1] = m_CameraPosition.y;
	inputs.camera[2] = m_CameraPosition.z;
	inputs.tone = m_ToneScale.x;
	inputs.mode = m_FogMode;
	inputs.passFog = m_ActiveSnapshot.fogMode;
	inputs.hdr = hdr;
	memcpy( inputs.color, m_FogColor, sizeof( inputs.color ) );
	inputs.pixelFog = pixelFog;
	inputs.srgbWrite = srgbWrite;
	inputs.gammaDisabled = m_ActiveSnapshot.fogGammaDisabled;
	// Unchanged inputs: the shaders already see these values; re-issue the (compare-filtered) register writes
	// in case other callers overwrote them, but keep the fixed-function constant version stable.
	if ( !m_bFogOutputsValid || memcmp( &inputs, &m_LastFogInputs, sizeof( inputs ) ) )
	{
		ZoneNamedN( fogRecompute, "DX12 FogRecompute", DX12_DRAW_ZONES_ACTIVE );
		m_LastFogInputs = inputs;
		m_bFogOutputsValid = true;
		++m_nFixedPSVersion;
		const float inverseRange = m_flFogEnd != m_flFogStart ? 1.f / ( m_flFogEnd - m_flFogStart ) : 1.f;
		const float density = clamp( m_flFogMaxDensity, 0.f, 1.f );
		SetFloat4DX12( m_FogVertexParams, m_flFogEnd * inverseRange, 1.f, 1.f - density, inverseRange );
		SetFloat4DX12( m_FogCameraParams, m_CameraPosition.x, m_CameraPosition.y, m_CameraPosition.z, m_flFogZ );
		SetFloat4DX12( m_FogPixelParams, 0.f, m_flFogZ, 1.f, 0.f );
		// Only uploaded to a pixel fog register, so computed as if one is bound; register changes need no recompute.
		if ( pixelFog && m_ActiveSnapshot.fogMode != SHADER_FOGMODE_DISABLED )
		{
			m_FogPixelParams[0] = m_FogMode == MATERIAL_FOG_LINEAR_BELOW_FOG_Z ? 0.f : m_flFogStart * inverseRange;
			m_FogPixelParams[2] = m_FogMode == MATERIAL_FOG_LINEAR_BELOW_FOG_Z ? 1.f : density;
			m_FogPixelParams[3] = inverseRange;
		}
		float color[3] = { 0.f, 0.f, 0.f };
		const ShaderFogMode_t passFog = m_ActiveSnapshot.fogMode;
		if ( passFog == SHADER_FOGMODE_FOGCOLOR )
		{
			for ( int i = 0; i < 3; ++i )
				color[i] = m_FogColor[i] / 255.f;
		}
		else if ( passFog == SHADER_FOGMODE_WHITE )
		{
			for ( float &c : color )
				c = 1.f;
		}
		else if ( passFog == SHADER_FOGMODE_GREY || passFog == SHADER_FOGMODE_OO_OVERBRIGHT )
		{
			for ( float &c : color )
				c = 128.f / 255.f;
		}
		const bool correctGamma = !m_ActiveSnapshot.fogGammaDisabled && passFog != SHADER_FOGMODE_BLACK && passFog != SHADER_FOGMODE_WHITE;
		SetFloat4DX12( m_FogPixelColor, 0.f, 0.f, 0.f, 1.f / 192.f );
		for ( int i = 0; i < 3; ++i )
		{
			float fixed = color[i];
			if ( correctGamma )
			{
				if ( srgbWrite )
					fixed = GammaToLinear( fixed );
				if ( hdr == HDR_TYPE_INTEGER )
					fixed *= srgbWrite ? m_ToneScale.x : LinearToGammaFullRange( m_ToneScale.x );
			}
			m_RasterFogColor[i] = clamp( fixed, 0.f, 1.f );
			if ( pixelFog && passFog != SHADER_FOGMODE_DISABLED )
			{
				m_FogPixelColor[i] = ( srgbWrite || m_FogMode == MATERIAL_FOG_LINEAR_BELOW_FOG_Z ) ? GammaToLinear_HardwareSpecific( color[i] ) : color[i];
				if ( correctGamma && hdr == HDR_TYPE_INTEGER )
					m_FogPixelColor[i] *= m_ToneScale.x;
			}
		}
	}
	SetVertexShaderConstant( VERTEX_SHADER_FOG_PARAMS, m_FogVertexParams, 1 );
	SetVertexShaderConstant( VERTEX_SHADER_CAMERA_POS, m_FogCameraParams, 1 );
	if ( m_nPixelFogRegister >= 0 )
		SetPixelShaderConstant( m_nPixelFogRegister, m_FogPixelParams, 1 );
	SetPixelShaderConstant( LINEAR_FOG_COLOR, m_FogPixelColor, 1 );
}

//-----------------------------------------------------------------------------
// Purpose: Binds the pixel fog parameters to a register and restores the cached fog constants
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetPixelShaderFogParams( int reg )
{
	if ( reg < 0 || reg >= static_cast<int>( ARRAYSIZE( m_PsFloat ) ) )
		return;
	// Recompute only when an input changed; otherwise restore the cached values, since the
	// material may have written these registers after the previous commit.
	// Fog outputs do not depend on the register; the new register just receives them below.
	m_nPixelFogRegister = reg;
	const bool recompute = m_bFogDirty || !m_bFogOutputsValid;
	CommitFogState();
	if ( !recompute && m_bFogOutputsValid )
	{
		SetVertexShaderConstant( VERTEX_SHADER_FOG_PARAMS, m_FogVertexParams, 1 );
		SetVertexShaderConstant( VERTEX_SHADER_CAMERA_POS, m_FogCameraParams, 1 );
		SetPixelShaderConstant( m_nPixelFogRegister, m_FogPixelParams, 1 );
		SetPixelShaderConstant( LINEAR_FOG_COLOR, m_FogPixelColor, 1 );
	}
}

//-----------------------------------------------------------------------------
// Purpose: Ambient cube upload to the vertex / pixel registers (and the native PS engine block)
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetVertexShaderStateAmbientLightCube()
{
	SetVertexShaderConstant( VERTEX_SHADER_AMBIENT_LIGHT, m_AmbientCube[0], 6 );
}

void CShaderAPIDX12::SetPixelShaderStateAmbientLightCube( int reg, bool forceBlack )
{
	static constexpr float black[24]{};
	const float *cube = forceBlack ? black : m_AmbientCube[0];
	SetPixelShaderConstant( reg, cube, 6 );
	// Native pixel shaders read the same values from DX12PSEngine.cAmbientCube.
	if ( memcmp( m_NativePSEngine.cAmbientCube, cube, sizeof( m_NativePSEngine.cAmbientCube ) ) )
	{
		memcpy( m_NativePSEngine.cAmbientCube, cube, sizeof( m_NativePSEngine.cAmbientCube ) );
		++m_nNativePSEngineVersion;
	}
}

//-----------------------------------------------------------------------------
// Purpose: Indices of the enabled lights, spot lights first, then point, then directional (stable)
//-----------------------------------------------------------------------------
int CShaderAPIDX12::SortLocalLights( int ( &indices )[4] ) const
{
	int count = 0;
	for ( int i = 0; i < static_cast<int>( ARRAYSIZE( m_Lights ) ); ++i )
	{
		const LightType_t type = m_Lights[i].m_Type;
		if ( type != MATERIAL_LIGHT_POINT && type != MATERIAL_LIGHT_SPOT && type != MATERIAL_LIGHT_DIRECTIONAL )
			continue;
		int position = count;
		while ( position > 0 && LightSortRankDX12( m_Lights[indices[position - 1]].m_Type ) > LightSortRankDX12( type ) )
		{
			indices[position] = indices[position - 1];
			--position;
		}
		indices[position] = i;
		++count;
	}
	return count;
}

//-----------------------------------------------------------------------------
// Purpose: Uploads the fixed-function/vertex-lit light registers when the light state changed
//-----------------------------------------------------------------------------
void CShaderAPIDX12::CommitVertexLighting()
{
	if ( !m_bLightingDirty )
		return;
	int indices[4] = {};
	const int count = SortLocalLights( indices );
	for ( int i = 0; i < count; ++i )
	{
		const LightDesc_t &light = m_Lights[indices[i]];
		float constants[5][4]{};
		memcpy( constants[0], light.m_Color.Base(), 3 * sizeof( float ) );
		constants[0][3] = light.m_Type == MATERIAL_LIGHT_DIRECTIONAL ? 1.f : 0.f;
		if ( light.m_Type != MATERIAL_LIGHT_POINT )
			memcpy( constants[1], light.m_Direction.Base(), 3 * sizeof( float ) );
		constants[1][3] = light.m_Type == MATERIAL_LIGHT_SPOT ? 1.f : 0.f;
		if ( light.m_Type != MATERIAL_LIGHT_DIRECTIONAL )
			memcpy( constants[2], light.m_Position.Base(), 3 * sizeof( float ) );
		constants[2][3] = 1.f;
		if ( light.m_Type == MATERIAL_LIGHT_SPOT )
		{
			const float phi = MIN( light.m_Phi, float( M_PI ) );
			const float theta = MIN( light.m_Theta, phi - .001f );
			constants[3][0] = light.m_Falloff;
			constants[3][1] = cosf( theta * .5f );
			constants[3][2] = cosf( phi * .5f );
			constants[3][3] = constants[3][1] > constants[3][2] ? 1.f / ( constants[3][1] - constants[3][2] ) : 0.f;
		}
		else
		{
			constants[3][1] = constants[3][2] = constants[3][3] = 1.f;
		}
		constants[4][0] = light.m_Attenuation0;
		constants[4][1] = light.m_Attenuation1;
		constants[4][2] = light.m_Attenuation2;
		SetVertexShaderConstant( VERTEX_SHADER_LIGHTS + i * 5, constants[0], 5 );
	}
	const int loop[4] = { count, 0, 1, 0 };
	SetIntegerVertexShaderConstant( 0, loop, 1 );
	BOOL enabled[4] = { count > 0, count > 1, count > 2, count > 3 };
	SetBooleanVertexShaderConstant( VERTEX_SHADER_LIGHT_ENABLE_BOOL_CONST, enabled, 4 );
	m_bLightingDirty = false;
}

//-----------------------------------------------------------------------------
// Purpose: Uploads the pixel-shader light registers (and the native PS engine block)
//-----------------------------------------------------------------------------
void CShaderAPIDX12::CommitPixelShaderLighting( int reg )
{
	int indices[4] = {};
	const int count = SortLocalLights( indices );
	float constants[6][4]{};
	for ( int i = 0; i < count; ++i )
	{
		const LightDesc_t &light = m_Lights[indices[i]];
		const Vector position = light.m_Type == MATERIAL_LIGHT_DIRECTIONAL ? m_LightingOrigin - light.m_Direction * 10000.f : light.m_Position;
		if ( i < 3 )
		{
			memcpy( constants[i * 2], light.m_Color.Base(), 3 * sizeof( float ) );
			memcpy( constants[i * 2 + 1], position.Base(), 3 * sizeof( float ) );
		}
		else
			for ( int component = 0; component < 3; ++component )
			{
				constants[component][3] = light.m_Color[component];
				constants[component + 3][3] = position[component];
			}
	}
	SetPixelShaderConstant( reg, constants[0], 6 );
	// Native pixel shaders read the same values from DX12PSEngine.cLightInfo.
	if ( memcmp( m_NativePSEngine.cLightInfo, constants, sizeof( m_NativePSEngine.cLightInfo ) ) )
	{
		memcpy( m_NativePSEngine.cLightInfo, constants, sizeof( m_NativePSEngine.cLightInfo ) );
		++m_nNativePSEngineVersion;
	}
}

CMeshBuilder *CShaderAPIDX12::GetVertexModifyBuilder()
{
	return &m_VertexModifyBuilder;
}

const FlashlightState_t &CShaderAPIDX12::GetFlashlightState( VMatrix &worldToTexture ) const
{
	worldToTexture = m_FlashlightMatrix;
	return m_Flashlight;
}

bool CShaderAPIDX12::InFlashlightMode() const
{
	return m_pShaderUtil && m_pShaderUtil->InFlashlightMode();
}

bool CShaderAPIDX12::InEditorMode() const
{
	return m_bEditorMode;
}

MorphFormat_t CShaderAPIDX12::GetBoundMorphFormat()
{
	return m_pShaderUtil ? m_pShaderUtil->GetBoundMorphFormat() : 0;
}

//-----------------------------------------------------------------------------
// Purpose: Binds an engine standard texture: a registered handle, else the shader utility's binding
//-----------------------------------------------------------------------------
void CShaderAPIDX12::BindStandardTexture( Sampler_t sampler, StandardTextureId_t id )
{
	if ( id < 0 || id >= TEXTURE_MAX_STD_TEXTURES || sampler < 0 || sampler >= static_cast<int>( ARRAYSIZE( m_BoundTextures ) ) )
		return;
	if ( id == TEXTURE_DX12_INVERSE_COLOR_CORRECTION )
	{
		BindInverseColorCorrection( sampler );
		return;
	}
	const ShaderAPITextureHandle_t handle = m_StandardTextures[id];
	if ( handle != INVALID_SHADERAPI_TEXTURE_HANDLE )
		BindTexture( sampler, handle );
	else if ( m_pShaderUtil )
		m_pShaderUtil->BindStandardTexture( sampler, id );
}

//-----------------------------------------------------------------------------
// Purpose: Updates the tone-mapping scale constant; fog is recomputed only when the scale changed
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetToneMappingScaleLinear( const Vector &scale )
{
	const HDRType_t hdr = g_pHardwareConfigDX12 ? g_pHardwareConfigDX12->GetHDRType() : HDR_TYPE_NONE;
	const Vector next( hdr == HDR_TYPE_NONE ? 1.f : scale.x, GetLightMapScaleFactor(), hdr == HDR_TYPE_INTEGER ? MAX_HDR_OVERBRIGHT : 1.f );
	// Fog output and the gamma-space term depend only on these values; skip recomputation when unchanged.
	if ( !m_bToneScaleConstantValid || next != m_ToneScale )
	{
		m_ToneScale = next;
		m_bFogDirty = true;
		m_flToneScaleGamma = LinearToGammaFullRange( m_ToneScale.x );
		m_bToneScaleConstantValid = true;
	}
	const float constants[4] = { m_ToneScale.x, m_ToneScale.y, m_ToneScale.z, m_flToneScaleGamma };
	SetPixelShaderConstant( TONE_MAPPING_SCALE_PSH_CONSTANT, constants, 1 );
}

const Vector &CShaderAPIDX12::GetToneMappingScaleLinear( void ) const
{
	return m_ToneScale;
}

float CShaderAPIDX12::GetLightMapScaleFactor() const
{
	const HDRType_t hdr = g_pHardwareConfigDX12 ? g_pHardwareConfigDX12->GetHDRType() : HDR_TYPE_NONE;
	return hdr == HDR_TYPE_INTEGER ? MAX_HDR_OVERBRIGHT : GammaToLinearFullRange( 2.f );
}

//-----------------------------------------------------------------------------
// Purpose: Loads a 3x4 bone matrix into the model matrix palette
//-----------------------------------------------------------------------------
void CShaderAPIDX12::LoadBoneMatrix( int boneIndex, const float *m )
{
	if ( !m || boneIndex < 0 || boneIndex >= NUM_MODEL_TRANSFORMS )
		return;
	VMatrix &bone = m_Matrices[MATERIAL_MODEL + boneIndex];
	bone.Identity();
	memcpy( bone.Base(), m, 12 * sizeof( float ) );
	m_nMaxBoneLoaded = MAX( m_nMaxBoneLoaded, boneIndex );
	m_nMotionBoneRows = MAX( m_nMotionBoneRows, boneIndex + 1 );
	m_bTransformsDirty = true;
	if ( boneIndex == 0 )
		m_MatrixMode = MATERIAL_MODEL;
}

void CShaderAPIDX12::PerspectiveOffCenterX( double fovx, double aspect, double zNear, double zFar, double bottom, double top, double left, double right )
{
	VMatrix projection;
	MatrixBuildPerspectiveOffCenterX( projection, fovx, aspect, zNear, zFar, bottom, top, left, right );
	m_Matrices[m_MatrixMode] = m_Matrices[m_MatrixMode] * projection;
	MatrixChanged();
}

void CShaderAPIDX12::SetFloatRenderingParameter( int parm_number, float value )
{
	if ( parm_number == FLOAT_RENDERPARM_DX12_MOTION_STATIC_BOUND )
		return;
	if ( parm_number >= 0 && parm_number < (int)ARRAYSIZE( m_RenderingFloats ) )
		m_RenderingFloats[parm_number] = value;
}

//-----------------------------------------------------------------------------
// Stencil state
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetStencilEnable( bool onoff )
{
	m_bStencilEnabled = onoff;
}

void CShaderAPIDX12::SetStencilFailOperation( StencilOperation_t op )
{
	m_StencilFailOp = op;
}

void CShaderAPIDX12::SetStencilZFailOperation( StencilOperation_t op )
{
	m_StencilDepthFailOp = op;
}

void CShaderAPIDX12::SetStencilPassOperation( StencilOperation_t op )
{
	m_StencilPassOp = op;
}

void CShaderAPIDX12::SetStencilCompareFunction( StencilComparisonFunction_t cmpfn )
{
	m_StencilCompare = cmpfn;
}

void CShaderAPIDX12::SetStencilReferenceValue( int ref )
{
	m_nStencilRef = ref;
}

void CShaderAPIDX12::SetStencilTestMask( uint32 msk )
{
	m_nStencilReadMask = static_cast<uint8_t>( msk ) & kGameStencilMask;
}

void CShaderAPIDX12::SetStencilWriteMask( uint32 msk )
{
	m_nStencilWriteMask = static_cast<uint8_t>( msk ) & kGameStencilMask;
}

void CShaderAPIDX12::GetDXLevelDefaults( uint &max_dxlevel, uint &recommended_dxlevel )
{
	max_dxlevel = 95;
	recommended_dxlevel = 95;
}

const FlashlightState_t &CShaderAPIDX12::GetFlashlightStateEx( VMatrix &worldToTexture, ITexture **pFlashlightDepthTexture ) const
{
	worldToTexture = m_FlashlightMatrix;
	if ( pFlashlightDepthTexture )
		*pFlashlightDepthTexture = m_pFlashlightDepthTexture;
	return m_Flashlight;
}

float CShaderAPIDX12::GetAmbientLightCubeLuminance()
{
	float luminance = 0.f;
	for ( const float( &face )[4] : m_AmbientCube )
		luminance += .3f * face[0] + .59f * face[1] + .11f * face[2];
	return luminance / 6.f;
}

//-----------------------------------------------------------------------------
// Purpose: DX9-style light state summary (local light count, ambient, static vertex lighting)
//-----------------------------------------------------------------------------
void CShaderAPIDX12::GetDX9LightState( LightState_t *state ) const
{
	if ( !state )
		return;
	*state = {};
	int indices[4] = {};
	state->m_nNumLights = SortLocalLights( indices );
	for ( const float( &face )[4] : m_AmbientCube )
		if ( face[0] != 0.f || face[1] != 0.f || face[2] != 0.f )
		{
			state->m_bAmbientLight = true;
			break;
		}
	state->m_bStaticLightVertex = m_pRenderMesh && m_pRenderMesh->ColorMesh() != nullptr;
}

int CShaderAPIDX12::GetPixelFogCombo()
{
	return ShouldUsePixelFog() && m_FogMode == MATERIAL_FOG_LINEAR_BELOW_FOG_Z ? 1 : 0;
}

void CShaderAPIDX12::BindStandardVertexTexture( VertexTextureSampler_t sampler, StandardTextureId_t id )
{
	if ( id >= 0 && id < TEXTURE_MAX_STD_TEXTURES && sampler >= 0 && sampler < static_cast<int>( ARRAYSIZE( m_VertexTextures ) ) && m_pShaderUtil )
		m_pShaderUtil->BindStandardVertexTexture( sampler, id );
}

bool CShaderAPIDX12::IsHWMorphingEnabled() const
{
	return m_bMorphing;
}

void CShaderAPIDX12::GetStandardTextureDimensions( int *width, int *height, StandardTextureId_t id )
{
	if ( width )
		*width = 0;
	if ( height )
		*height = 0;
	if ( m_pShaderUtil && id >= 0 && id < TEXTURE_MAX_STD_TEXTURES )
		m_pShaderUtil->GetStandardTextureDimensions( width, height, id );
}

//-----------------------------------------------------------------------------
// Integer and boolean shader registers; a changed bank bumps its constant version
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetBooleanVertexShaderConstant( int var, BOOL const *values, int count, bool )
{
	if ( !values || var < 0 || count <= 0 )
		return;
	bool changed = false;
	for ( int i = 0; i < count && var + i < (int)ARRAYSIZE( m_VsBool ); ++i )
	{
		const bool value = values[i] != FALSE;
		if ( m_VsBool[var + i] != value )
		{
			m_VsBool[var + i] = value;
			changed = true;
		}
	}
	if ( changed )
		++m_ConstantVersions[2];
}

void CShaderAPIDX12::SetIntegerVertexShaderConstant( int var, int const *values, int count, bool )
{
	if ( !values || var < 0 || count <= 0 )
		return;
	bool changed = false;
	for ( int i = 0; i < count && var + i < (int)ARRAYSIZE( m_VsInt ); ++i )
		if ( memcmp( values + i * 4, m_VsInt[var + i], sizeof( int ) * 4 ) )
		{
			memcpy( m_VsInt[var + i], values + i * 4, sizeof( int ) * 4 );
			changed = true;
		}
	if ( changed )
		++m_ConstantVersions[1];
}

void CShaderAPIDX12::SetBooleanPixelShaderConstant( int var, BOOL const *values, int count, bool )
{
	if ( !values || var < 0 || count <= 0 )
		return;
	bool changed = false;
	for ( int i = 0; i < count && var + i < (int)ARRAYSIZE( m_PsBool ); ++i )
	{
		const bool value = values[i] != FALSE;
		if ( m_PsBool[var + i] != value )
		{
			m_PsBool[var + i] = value;
			changed = true;
		}
	}
	if ( changed )
		++m_ConstantVersions[5];
}

void CShaderAPIDX12::SetIntegerPixelShaderConstant( int var, int const *values, int count, bool )
{
	if ( !values || var < 0 || count <= 0 )
		return;
	bool changed = false;
	for ( int i = 0; i < count && var + i < (int)ARRAYSIZE( m_PsInt ); ++i )
		if ( memcmp( values + i * 4, m_PsInt[var + i], sizeof( int ) * 4 ) )
		{
			memcpy( m_PsInt[var + i], values + i * 4, sizeof( int ) * 4 );
			changed = true;
		}
	if ( changed )
		++m_ConstantVersions[4];
}

bool CShaderAPIDX12::ShouldWriteDepthToDestAlpha() const
{
	return m_FogMode != MATERIAL_FOG_LINEAR_BELOW_FOG_Z && GetIntRenderingParameter( INT_RENDERPARM_WRITE_DEPTH_TO_DESTALPHA ) != 0;
}

void CShaderAPIDX12::PushDeformation( DeformationBase_t const *deformation )
{
	if ( deformation && deformation->m_eType == DEFORMATION_CLAMP_TO_BOX_IN_WORLDSPACE )
		m_Deformations.AddToTail( *static_cast<const BoxDeformation_t *>( deformation ) );
	else if ( deformation )
		Warning( "ShaderAPIDX12: unsupported deformation type %d\n", deformation->m_eType );
}

void CShaderAPIDX12::PopDeformation()
{
	if ( !( m_Deformations.Count() == 0 ) )
		m_Deformations.RemoveMultipleFromTail( 1 );
}

int CShaderAPIDX12::GetNumActiveDeformations() const
{
	return static_cast<int>( m_Deformations.Count() );
}

void CShaderAPIDX12::SetStandardTextureHandle( StandardTextureId_t id, ShaderAPITextureHandle_t handle )
{
	if ( id >= 0 && id < TEXTURE_MAX_STD_TEXTURES )
		m_StandardTextures[id] = handle;
}

//-----------------------------------------------------------------------------
// Purpose: Unaligned reads of command buffer operands
//-----------------------------------------------------------------------------
static inline int ReadCommandIntDX12( const uint8 *pData )
{
	int nValue;
	memcpy( &nValue, pData, sizeof( nValue ) );
	return nValue;
}

static inline uint8 *ReadCommandPointerDX12( const uint8 *pData )
{
	uint8 *pValue;
	memcpy( &pValue, pData, sizeof( pValue ) );
	return pValue;
}

//-----------------------------------------------------------------------------
// Purpose: Interprets a material command buffer (CBCMD_* opcodes, nested JSR up to 20 deep)
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ExecuteCommandBuffer( uint8 *buffer )
{
	ZoneNamedN( commandDispatch, "DX12 ExecuteCommandBuffer sampled", DX12_ZONES_ACTIVE && ( m_nFrameCounter & 63 ) == 0 );
	if ( !buffer )
		return;
	uint8 *returns[20];
	int depth = 0;
	size_t steps = 0;
	for ( uint8 *pc = buffer; pc && steps++ < 1000000; )
	{
		int opcode = ReadCommandIntDX12( pc );
		pc += sizeof( int );
		switch ( opcode )
		{
		case CBCMD_END:
			if ( !depth )
				return;
			pc = returns[--depth];
			break;
		case CBCMD_JUMP:
			pc = ReadCommandPointerDX12( pc );
			break;
		case CBCMD_JSR:
			if ( depth == 20 )
			{
				Warning( "ShaderAPIDX12: command buffer call stack overflow\n" );
				return;
			}
			returns[depth++] = pc + sizeof( void * );
			pc = ReadCommandPointerDX12( pc );
			break;
		case CBCMD_SET_PIXEL_SHADER_FLOAT_CONST:
		case CBCMD_SET_VERTEX_SHADER_FLOAT_CONST:
		{
			int reg = ReadCommandIntDX12( pc ), count = ReadCommandIntDX12( pc + sizeof( int ) );
			pc += 2 * sizeof( int );
			if ( count < 0 || count > 256 )
			{
				Warning( "ShaderAPIDX12: invalid command buffer constant count\n" );
				return;
			}
			if ( opcode == CBCMD_SET_PIXEL_SHADER_FLOAT_CONST )
				SetPixelShaderConstant( reg, reinterpret_cast<const float *>( pc ), count );
			else
				SetVertexShaderConstant( reg, reinterpret_cast<const float *>( pc ), count );
			pc += static_cast<size_t>( count ) * 4 * sizeof( float );
			break;
		}
		case CBCMD_SET_VERTEX_SHADER_FLOAT_CONST_REF:
		{
			int reg = ReadCommandIntDX12( pc ), count = ReadCommandIntDX12( pc + sizeof( int ) );
			pc += 2 * sizeof( int );
			const float *values = nullptr;
			memcpy( &values, pc, sizeof( values ) );
			pc += sizeof( values );
			if ( count < 0 || count > 256 )
				return;
			SetVertexShaderConstant( reg, values, count );
			break;
		}
		case CBCMD_SETPIXELSHADERFOGPARAMS:
			SetPixelShaderFogParams( ReadCommandIntDX12( pc ) );
			pc += sizeof( int );
			break;
		case CBCMD_STORE_EYE_POS_IN_PSCONST:
		{
			float eye[4] = { m_CameraPosition.x, m_CameraPosition.y, m_CameraPosition.z, 1.f };
			SetPixelShaderConstant( ReadCommandIntDX12( pc ), eye, 1 );
			pc += sizeof( int );
			break;
		}
		case CBCMD_COMMITPIXELSHADERLIGHTING:
			CommitPixelShaderLighting( ReadCommandIntDX12( pc ) );
			pc += sizeof( int );
			break;
		case CBCMD_SETPIXELSHADERSTATEAMBIENTLIGHTCUBE:
			SetPixelShaderStateAmbientLightCube( ReadCommandIntDX12( pc ), false );
			pc += sizeof( int );
			break;
		case CBCMD_SETAMBIENTCUBEDYNAMICSTATEVERTEXSHADER:
			SetVertexShaderStateAmbientLightCube();
			break;
		case CBCMD_SET_DEPTH_FEATHERING_CONST:
		{
			int reg = ReadCommandIntDX12( pc );
			float scale;
			memcpy( &scale, pc + sizeof( int ), sizeof( scale ) );
			pc += sizeof( int ) + sizeof( scale );
			SetDepthFeatheringPixelShaderConstant( reg, scale );
			break;
		}
		case CBCMD_BIND_STANDARD_TEXTURE:
		{
			int sampler = ReadCommandIntDX12( pc ), id = ReadCommandIntDX12( pc + sizeof( int ) );
			pc += 2 * sizeof( int );
			if ( id >= 0 && id < TEXTURE_MAX_STD_TEXTURES )
				BindStandardTexture( static_cast<Sampler_t>( sampler ), static_cast<StandardTextureId_t>( id ) );
			break;
		}
		case CBCMD_BIND_SHADERAPI_TEXTURE_HANDLE:
		{
			int sampler = ReadCommandIntDX12( pc );
			pc += sizeof( int );
			ShaderAPITextureHandle_t handle;
			memcpy( &handle, pc, sizeof( handle ) );
			pc += sizeof( handle );
			BindTexture( static_cast<Sampler_t>( sampler ), handle );
			break;
		}
		case CBCMD_SET_PSHINDEX:
			SetPixelShaderIndex( ReadCommandIntDX12( pc ) );
			pc += sizeof( int );
			break;
		case CBCMD_SET_VSHINDEX:
			SetVertexShaderIndex( ReadCommandIntDX12( pc ) );
			pc += sizeof( int );
			break;
		default:
			Warning( "ShaderAPIDX12: unsupported material command opcode %d\n", opcode );
			return;
		}
	}
	Warning( "ShaderAPIDX12: command buffer exceeded execution limit\n" );
}

//-----------------------------------------------------------------------------
// Purpose: Packs the active box deformations selected by mask into float4 constants
//-----------------------------------------------------------------------------
int CShaderAPIDX12::GetPackedDeformationInformation( int mask, float *constants, int byteCount, int maximum, int *combos ) const
{
	if ( maximum < 0 || byteCount < 0 )
		return 0;
	if ( combos )
		memset( combos, 0, maximum * sizeof( int ) );
	if ( !constants || !combos )
		return 0;
	int found = 0;
	constexpr int floats = 16;
	for ( const BoxDeformation_t *it = m_Deformations.begin(); it != m_Deformations.end() && found < maximum; ++it )
	{
		if ( !( static_cast<unsigned int>( mask ) & ( 1u << static_cast<unsigned int>( it->m_eType ) ) ) || byteCount < static_cast<int>( floats * sizeof( float ) ) )
			continue;
		const float values[floats] = { it->m_SourceMins.x, it->m_SourceMins.y, it->m_SourceMins.z, it->m_flPad0, it->m_SourceMaxes.x, it->m_SourceMaxes.y, it->m_SourceMaxes.z, it->m_flPad1, it->m_ClampMins.x, it->m_ClampMins.y, it->m_ClampMins.z, it->m_flPad2, it->m_ClampMaxes.x, it->m_ClampMaxes.y, it->m_ClampMaxes.z, it->m_flPad3 };
		memcpy( constants, values, sizeof( values ) );
		constants += floats;
		byteCount -= sizeof( values );
		combos[found++] = it->m_eType;
	}
	return found;
}

void CShaderAPIDX12::MarkUnusedVertexFields( unsigned int flags, int count, bool *unused )
{
	m_nUnusedVertexFields = flags;
	memset( m_UnusedTextureCoordinates, 0, sizeof( m_UnusedTextureCoordinates ) );
	if ( unused && count > 0 )
		memcpy( m_UnusedTextureCoordinates, unused, MIN( count, static_cast<int>( ARRAYSIZE( m_UnusedTextureCoordinates ) ) ) * sizeof( bool ) );
}

//-----------------------------------------------------------------------------
// Purpose: Color correction weights from the shader utility, or the identity default
//-----------------------------------------------------------------------------
void CShaderAPIDX12::GetCurrentColorCorrection( ShaderColorCorrectionInfo_t *info )
{
	if ( !info )
		return;
	if ( m_pShaderUtil )
		m_pShaderUtil->GetCurrentColorCorrection( info );
	else
	{
		*info = {};
		info->m_flDefaultWeight = 1.f;
	}
}

//-----------------------------------------------------------------------------
// Purpose: Uploads (near, far) distances derived from the projection matrix
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetPSNearAndFarZ( int reg )
{
	const VMatrix &projection = m_Matrices[MATERIAL_PROJECTION];
	const float z = projection[2][2], w = projection[2][3];
	if ( z == 0.f )
		return;
	const float nearDistance = w / z;
	if ( nearDistance + w == 0.f )
		return;
	const float farDistance = w * nearDistance / ( nearDistance + w );
	float values[4] = { nearDistance, farDistance, 0.f, 0.f };
	SetPixelShaderConstant( reg, values, 1 );
}

//-----------------------------------------------------------------------------
// Purpose: shaderapidx8.cpp:5225-5253 (PC): x = dest-alpha depth range / scale (192 outside float HDR), yzw = 0.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetDepthFeatheringPixelShaderConstant( int reg, float scale )
{
	const float values[4] = { 192.f / scale, 0.f, 0.f, 0.f };
	SetPixelShaderConstant( reg, values, 1 );
}

int CShaderAPIDX12::GetPixelFogCombo1( bool supportsRadial )
{
	return !ShouldUsePixelFog() ? 0 : ( m_FogMode == MATERIAL_FOG_LINEAR_BELOW_FOG_Z ? 1 : ( supportsRadial && m_bFogRadial ? 2 : 0 ) );
}

void CShaderAPIDX12::ClearColor3ub( unsigned char r, unsigned char g, unsigned char b )
{
	ClearColor4ub( r, g, b, 255 );
}

void CShaderAPIDX12::ClearColor4ub( unsigned char r, unsigned char g, unsigned char b, unsigned char a )
{
	m_ClearColor[0] = r / 255.0f;
	m_ClearColor[1] = g / 255.0f;
	m_ClearColor[2] = b / 255.0f;
	m_ClearColor[3] = a / 255.0f;
}

//-----------------------------------------------------------------------------
// Purpose: Releases every device-owned resource; safe to call repeatedly and before initialization
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ShutdownDeviceResources()
{
	SetShaderPrecacheAccepting( false );
	InvalidatePropPrepass();
	// Ends the generation thread: a running thread keeps this module loaded (the CRT pins it), and the statics would
	// then be destroyed at process exit, after dxcompiler.dll is gone.
	m_PropLods.reset();
	m_pBoundMaterial = nullptr;
	m_pBoundMaterialPage = nullptr;
	ProcessPendingTextureDeletes();
	// Stop logical intervals before the final Submit: it must not resume them on its new list.
	StopOcclusionQueriesForShutdown();
	if ( m_pDevice && m_pDevice->IsRecordingOwner() && m_pDevice->CommandList() )
		m_pDevice->Submit( true );
	// Also drain CPU replay if the device rejected Submit; recorded commands contain raw query pointers.
	if ( m_pDevice ) m_pDevice->FlushSubmissions();
	if ( m_pDevice ) m_pDevice->Lighting().Shutdown();
	ReleaseTextureDeviceResources();
	for ( OcclusionQueryDX12 *query : m_OcclusionQueries )
		delete query;
	m_OcclusionQueries.RemoveAll();
	for ( auto &page : m_OcclusionReadbackPages )
		page.Reset();
	m_OcclusionReadbackFreeSlots.Purge();
	m_nOcclusionReadbackSlots = 0;
	ReleaseNativeCompute();
	m_pComputeRoot.Reset();
	m_ComputePipelines.RemoveAll();
	for ( ShaderRecordDX12 *pRecord : m_ComputeShaderRecords )
		delete pRecord;
	m_ComputeShaderRecords.RemoveAll();
	m_Pipeline.Shutdown();
	for ( CMeshDX12 *mesh : m_DynamicMeshes )
	{
		mesh->Vertices().NativeResourceRef().Reset();
		mesh->Indices().NativeResourceRef().Reset();
	}
	if ( m_pFlexMesh )
	{
		m_pFlexMesh->Vertices().NativeResourceRef().Reset();
		m_pFlexMesh->Indices().NativeResourceRef().Reset();
	}
	for ( CachedResourceDescDX12 &cached : m_TargetDescs )
		cached = CachedResourceDescDX12{};
	++m_nNamedResolveEpoch;
	++m_nPipelineMemoEpoch;
	SetDevice( nullptr );
}

//-----------------------------------------------------------------------------
// Purpose: Binds the shader API to a freshly initialized device and creates the pipeline caches
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::InitializeDeviceResources( CShaderDeviceDX12 *pDevice )
{
	ShutdownDeviceResources();
	SetDevice( pDevice );
	SetShaderUtil( g_pShaderDeviceMgrDX12 ? g_pShaderDeviceMgrDX12->HostShaderUtil() : nullptr );
	ConVarRef pixelFog( "r_pixelfog", true );
	m_pPixelFogConVar = pixelFog.IsValid() ? static_cast<ConVar *>( pixelFog.GetLinkedConVar() ) : nullptr;
	m_bFogDirty = true;
	if ( !pDevice->NativeDevice() || !m_Pipeline.Initialize( pDevice->NativeDevice(), pDevice->PerformanceTier() == SHADERAPIDX12_ADAPTER_TIER_LOW, g_pShaderDeviceMgrDX12 ? g_pShaderDeviceMgrDX12->HostFileSystem() : nullptr ) )
	{
		Warning( "ShaderAPIDX12: pipeline initialization failed\n" );
		ShutdownDeviceResources();
		return false;
	}
	// Pipelines still compiling on the pipeline cache's workers draw with this pixel stage (pipeline_dx12.h).
	if ( ShaderRecordDX12 *fallback = ResolveNamedShader( "pso_fallback_ps51", true, 0, 0 ) )
		m_Pipeline.SetFallbackPixelShader( fallback->Bytecode() );
	else
		DevWarning( "ShaderAPIDX12: pso_fallback_ps51 missing; draws whose pipeline is compiling are skipped\n" );
	InitializeNativeCompute();
	pDevice->Lighting().Initialize( pDevice, this );
	SetShaderPrecacheAccepting( true );
	return true;
}

bool CShaderAPIDX12::SetMode( void *hwnd, int adapter, const ShaderDeviceInfo_t &info )
{
	return g_pShaderDeviceMgrDX12 && g_pShaderDeviceMgrDX12->SetMode( hwnd, adapter, info ) != nullptr;
}

void CShaderAPIDX12::BindVertexShader( VertexShaderHandle_t shader )
{
	m_hBoundVS = shader;
	m_bNamedVertexShaderDirty = false;
	m_bBoundVertexShaderIsNamed = false;
	m_BoundNamedCombos[0] = nullptr;
}

void CShaderAPIDX12::BindGeometryShader( GeometryShaderHandle_t hGeometryShader )
{
	m_hBoundGS = hGeometryShader;
}

void CShaderAPIDX12::BindPixelShader( PixelShaderHandle_t shader )
{
	m_hBoundPS = shader;
	m_bNamedPixelShaderDirty = false;
	m_bBoundPixelShaderIsNamed = false;
	m_BoundNamedCombos[1] = nullptr;
}

void CShaderAPIDX12::SetRasterState( const ShaderRasterState_t &state )
{
	m_RasterState = state;
	m_bRasterOverride = true;
	m_CullMode = state.m_CullMode;
}

void CShaderAPIDX12::ChangeVideoMode( const ShaderDeviceInfo_t &info )
{
	if ( m_pDevice && !m_pDevice->ChangeMode( info ) )
		Warning( "ShaderAPIDX12: video mode change failed\n" );
}

// Values, not object bytes, define snapshot identity. Normalize signed zero; retain
// other float bit patterns so equality is reflexive even for an identical NaN.
template <typename T> static uint64_t SnapshotFieldDX12( T value )
{
	return static_cast<uint64_t>( value );
}

static uint64_t SnapshotFieldDX12( float value )
{
	uint32_t bits = 0;
	if ( value != 0.f )
		memcpy( &bits, &value, sizeof( bits ) );
	return bits;
}

static uint64_t SnapshotFieldDX12( InternedNameDX12 value )
{
	// Interning is case-sensitive and module-lifetime, independent of shader records.
	return reinterpret_cast<uintptr_t>( value.text );
}

template <typename T>
static uint64_t SnapshotFieldDX12( const T *value )
{
	return reinterpret_cast<uintptr_t>( value );
}

template <typename Visitor>
void CShaderAPIDX12::Snapshot::VisitIdentity( const Snapshot &other, Visitor &&visit ) const
{
#define SNAPSHOT_FIELD( field ) visit( field, other.field )
	SNAPSHOT_FIELD( translucent );
	SNAPSHOT_FIELD( alphaTest );
	SNAPSHOT_FIELD( depthWrite );
	SNAPSHOT_FIELD( depthTest );
	SNAPSHOT_FIELD( shaders );
	SNAPSHOT_FIELD( colorWrites );
	SNAPSHOT_FIELD( alphaWrites );
	SNAPSHOT_FIELD( culling );
	SNAPSHOT_FIELD( stencil );
	SNAPSHOT_FIELD( alphaToCoverage );
	SNAPSHOT_FIELD( separateAlpha );
	SNAPSHOT_FIELD( srgbWrite );
	SNAPSHOT_FIELD( fogGammaDisabled );
	SNAPSHOT_FIELD( fogMode );
	SNAPSHOT_FIELD( alphaReference );
	SNAPSHOT_FIELD( alphaFunction );
	SNAPSHOT_FIELD( blendSource );
	SNAPSHOT_FIELD( blendDestination );
	SNAPSHOT_FIELD( blendAlphaSource );
	SNAPSHOT_FIELD( blendAlphaDestination );
	SNAPSHOT_FIELD( blendOperation );
	SNAPSHOT_FIELD( blendAlphaOperation );
	SNAPSHOT_FIELD( stencilFunction );
	SNAPSHOT_FIELD( stencilFail );
	SNAPSHOT_FIELD( stencilDepthFail );
	SNAPSHOT_FIELD( stencilPass );
	SNAPSHOT_FIELD( stencilReadMask );
	SNAPSHOT_FIELD( stencilWriteMask );
	SNAPSHOT_FIELD( stencilReference );
	SNAPSHOT_FIELD( depthFunction );
	SNAPSHOT_FIELD( format );
	SNAPSHOT_FIELD( usage );
	SNAPSHOT_FIELD( vertexShaderName );
	SNAPSHOT_FIELD( pixelShaderName );
	SNAPSHOT_FIELD( staticVertexIndex );
	SNAPSHOT_FIELD( staticPixelIndex );
	SNAPSHOT_FIELD( geometryShader );
	SNAPSHOT_FIELD( hullShader );
	SNAPSHOT_FIELD( domainShader );
	SNAPSHOT_FIELD( morph );
	SNAPSHOT_FIELD( comparisonSamplerMask );
	SNAPSHOT_FIELD( srgbReadMask );
	SNAPSHOT_FIELD( polygonOffset );
	SNAPSHOT_FIELD( polyFront );
	SNAPSHOT_FIELD( polyBack );
	SNAPSHOT_FIELD( fixed.format );
	SNAPSHOT_FIELD( fixed.drawFlags );
	SNAPSHOT_FIELD( fixed.texCoordCount );
	SNAPSHOT_FIELD( fixed.highresSamplerMask );
	SNAPSHOT_FIELD( fixed.customPipe );
	SNAPSHOT_FIELD( fixed.lighting );
	SNAPSHOT_FIELD( fixed.specular );
	SNAPSHOT_FIELD( fixed.vertexBlend );
	SNAPSHOT_FIELD( fixed.constantColor );
	SNAPSHOT_FIELD( fixed.alphaPipe );
	SNAPSHOT_FIELD( fixed.constantAlpha );
	SNAPSHOT_FIELD( fixed.vertexAlpha );
	SNAPSHOT_FIELD( fixed.alphaTest );
	SNAPSHOT_FIELD( fixed.flatShade );
	SNAPSHOT_FIELD( fixed.alphaFunction );
	SNAPSHOT_FIELD( fixed.materialSource );
	SNAPSHOT_FIELD( fixed.fogMode );
	for ( int stage = 0; stage < 16; ++stage )
	{
		SNAPSHOT_FIELD( fixed.textureEnabled[stage] );
		SNAPSHOT_FIELD( fixed.texgen[stage] );
		SNAPSHOT_FIELD( fixed.textureAlpha[stage] );
		SNAPSHOT_FIELD( fixed.textureTypes[stage] );
		SNAPSHOT_FIELD( fixed.overbright[stage] );
		SNAPSHOT_FIELD( fixed.texgenParam[stage] );
		SNAPSHOT_FIELD( fixed.colorOp[stage] );
		SNAPSHOT_FIELD( fixed.alphaOp[stage] );
		SNAPSHOT_FIELD( fixed.colorArg1[stage] );
		SNAPSHOT_FIELD( fixed.colorArg2[stage] );
		SNAPSHOT_FIELD( fixed.alphaArg1[stage] );
		SNAPSHOT_FIELD( fixed.alphaArg2[stage] );
	}
#undef SNAPSHOT_FIELD
}

uint64_t CShaderAPIDX12::Snapshot::Fingerprint() const
{
	uint64_t hash = 1469598103934665603ull;
	VisitIdentity( *this, [&]( const auto &value, const auto & )
	{
		hash ^= SnapshotFieldDX12( value );
		hash *= 1099511628211ull;
	} );
	return hash;
}

bool CShaderAPIDX12::Snapshot::Matches( const Snapshot &other ) const
{
	bool equal = true;
	VisitIdentity( other, [&]( const auto &a, const auto &b )
	{
		equal = equal && SnapshotFieldDX12( a ) == SnapshotFieldDX12( b );
	} );
	return equal;
}

//-----------------------------------------------------------------------------
// Purpose: Captures canonical immutable shadow state; duplicate captures retain their live handle
//-----------------------------------------------------------------------------
StateSnapshot_t CShaderAPIDX12::TakeSnapshot()
{
	Snapshot snapshot = m_ShadowState;
	if ( g_pShaderShadowDX12 )
	{
		const CShaderShadowDX12 &shadow = *g_pShaderShadowDX12;
		snapshot.translucent = shadow.Blending();
		snapshot.alphaTest = shadow.AlphaTest();
		snapshot.depthWrite = shadow.DepthWrites();
		snapshot.depthTest = shadow.DepthTest();
		snapshot.colorWrites = shadow.ColorWrites();
		snapshot.alphaWrites = shadow.AlphaWrites();
		snapshot.culling = shadow.CullEnabled();
		snapshot.stencil = shadow.StencilEnabled();
		snapshot.alphaToCoverage = shadow.AlphaToCoverage();
		snapshot.fogMode = shadow.FogModeValue();
		snapshot.fogGammaDisabled = shadow.FogGammaDisabled();
		snapshot.srgbWrite = shadow.SRGBWrite();
		snapshot.srgbReadMask = shadow.SRGBReadMask();
		snapshot.alphaReference = shadow.AlphaReference();
		snapshot.alphaFunction = shadow.AlphaFunction();
		snapshot.blendSource = shadow.BlendSource();
		snapshot.blendDestination = shadow.BlendDestination();
		snapshot.separateAlpha = shadow.SeparateAlphaBlending();
		snapshot.blendAlphaSource = shadow.BlendAlphaSource();
		snapshot.blendAlphaDestination = shadow.BlendAlphaDestination();
		snapshot.blendOperation = shadow.BlendOperation();
		snapshot.blendAlphaOperation = shadow.BlendAlphaOperation();
		snapshot.stencilFunction = shadow.StencilFunction();
		snapshot.stencilFail = shadow.StencilFailOperation();
		snapshot.stencilDepthFail = shadow.StencilDepthFailOperation();
		snapshot.stencilPass = shadow.StencilPassOperation();
		snapshot.stencilReadMask = shadow.StencilTestMask() & kGameStencilMask;
		snapshot.stencilWriteMask = shadow.StencilWriteMask() & kGameStencilMask;
		snapshot.stencilReference = shadow.StencilReferenceValue();
		snapshot.depthFunction = shadow.DepthFunction();
		snapshot.vertexShaderName = InternShaderNameDX12( shadow.VertexShaderName().Get() );
		snapshot.pixelShaderName = InternShaderNameDX12( shadow.PixelShaderName().Get() );
		snapshot.staticVertexIndex = shadow.StaticVertexIndex();
		snapshot.staticPixelIndex = shadow.StaticPixelIndex();
		const ShadowShaderDX12 &gs = shadow.GeometryShader(), &hs = shadow.HullShader(), &ds = shadow.DomainShader();
		snapshot.geometryShader = ResolveExtraShader( gs.name.Get(), gs.staticIndex, VcsStage::Geometry );
		snapshot.hullShader = ResolveExtraShader( hs.name.Get(), hs.staticIndex, VcsStage::Hull );
		snapshot.domainShader = ResolveExtraShader( ds.name.Get(), ds.staticIndex, VcsStage::Domain );
		snapshot.extraStagesValid = ( !!snapshot.hullShader == !!snapshot.domainShader ) &&
		    ( !snapshot.geometryShader || snapshot.geometryShader->bytecode.BytecodeLength ) &&
		    ( !snapshot.hullShader || snapshot.hullShader->bytecode.BytecodeLength ) &&
		    ( !snapshot.domainShader || snapshot.domainShader->bytecode.BytecodeLength );
		snapshot.shaders = !snapshot.vertexShaderName.empty() && !snapshot.pixelShaderName.empty();
		snapshot.format = shadow.VertexFormat();
		snapshot.usage = snapshot.format;
		snapshot.morph = shadow.MorphFormat();
		snapshot.comparisonSamplerMask = shadow.ComparisonSamplerMask();
		snapshot.polygonOffset = shadow.PolyOffset();
		snapshot.polyFront = shadow.PolyModeFront();
		snapshot.polyBack = shadow.PolyModeBack();
		FixedFunctionStateDX12 &ff = snapshot.fixed;
		ff.drawFlags = shadow.DrawFlagsValue();
		ff.customPipe = shadow.CustomPixelPipe();
		ff.lighting = shadow.Lighting();
		ff.specular = shadow.Specular();
		ff.vertexBlend = shadow.VertexBlend();
		ff.constantColor = shadow.ConstantColor();
		ff.alphaPipe = shadow.AlphaPipe();
		ff.constantAlpha = shadow.ConstantAlpha();
		ff.vertexAlpha = shadow.VertexAlpha();
		ff.materialSource = shadow.DiffuseMaterialSource();
		ff.fogMode = shadow.FogModeValue();
		ff.texCoordCount = shadow.CustomTextureStageCount();
		ff.alphaTest = snapshot.alphaTest || ( snapshot.translucent && snapshot.blendSource == SHADER_BLEND_SRC_ALPHA && snapshot.blendDestination == SHADER_BLEND_ONE_MINUS_SRC_ALPHA );
		ff.alphaFunction = snapshot.alphaTest ? snapshot.alphaFunction : SHADER_ALPHAFUNC_GEQUAL;
		if ( !snapshot.alphaTest && ff.alphaTest )
			snapshot.alphaReference = 1.f / 255.f;
		if ( snapshot.alphaToCoverage && ( snapshot.alphaTest == false || snapshot.translucent ) )
			snapshot.alphaToCoverage = false;
		for ( int stage = 0; stage < 16; ++stage )
		{
			ff.textureEnabled[stage] = shadow.TextureEnabled( stage );
			ff.texgen[stage] = shadow.TexGenEnabled( stage );
			ff.textureAlpha[stage] = shadow.TextureAlphaEnabled( stage );
			ff.texgenParam[stage] = shadow.TexGenParam( stage );
			ff.overbright[stage] = shadow.Overbright( stage );
			ff.colorOp[stage] = shadow.TextureOperation( stage, SHADER_TEXCHANNEL_COLOR );
			ff.alphaOp[stage] = shadow.TextureOperation( stage, SHADER_TEXCHANNEL_ALPHA );
			ff.colorArg1[stage] = shadow.TextureArgument( stage, SHADER_TEXCHANNEL_COLOR, 0 );
			ff.colorArg2[stage] = shadow.TextureArgument( stage, SHADER_TEXCHANNEL_COLOR, 1 );
			ff.alphaArg1[stage] = shadow.TextureArgument( stage, SHADER_TEXCHANNEL_ALPHA, 0 );
			ff.alphaArg2[stage] = shadow.TextureArgument( stage, SHADER_TEXCHANNEL_ALPHA, 1 );
		}
		if ( snapshot.vertexShaderName.empty() )
		{
			VertexFormat_t format = VERTEX_POSITION;
			const unsigned flags = ff.drawFlags;
			if ( ( flags & SHADER_DRAW_NORMAL ) || ff.lighting || ff.specular )
				format |= VERTEX_NORMAL;
			if ( ( flags & SHADER_DRAW_COLOR ) || ff.lighting )
				format |= VERTEX_COLOR;
			if ( flags & SHADER_DRAW_SPECULAR )
				format |= VERTEX_SPECULAR;
			if ( flags & SHADER_TEXCOORD_MASK )
				format |= VERTEX_TEXCOORD_SIZE( 0, 2 );
			if ( flags & SHADER_LIGHTMAP_TEXCOORD_MASK )
				format |= VERTEX_TEXCOORD_SIZE( 1, 2 );
			if ( flags & SHADER_SECONDARY_TEXCOORD_MASK )
				format |= VERTEX_TEXCOORD_SIZE( 2, 2 );
			if ( ff.vertexBlend )
				format |= VERTEX_BONEWEIGHT( 2 ) | VERTEX_BONE_INDEX;
			snapshot.format = format;
			snapshot.usage = format;
		}
		ff.format = snapshot.format;
	}
	if ( !snapshot.vertexShaderName.empty() )
		m_NamedShaderReferences[m_NamedShaderReferences.Insert( NamedShaderKeyView{ snapshot.vertexShaderName.c_str(), snapshot.staticVertexIndex, -1, false }, true )] = true;
	if ( !snapshot.pixelShaderName.empty() )
		m_NamedShaderReferences[m_NamedShaderReferences.Insert( NamedShaderKeyView{ snapshot.pixelShaderName.c_str(), snapshot.staticPixelIndex, -1, true }, true )] = true;
	const SnapshotKey key{ snapshot.Fingerprint(), &snapshot };
	const UtlHashHandle_t existing = m_SnapshotIndex.Find( key );
	if ( existing != m_SnapshotIndex.InvalidHandle() )
		return m_SnapshotIndex[existing];
	if ( !!snapshot.hullShader != !!snapshot.domainShader )
		Warning( "ShaderAPIDX12: tessellation requires both a hull and a domain shader\n" );
	// StateSnapshot_t is a signed short. Never reset live handles on a level change,
	// and never let exhaustion propagate -1 into material vertex-format/mesh creation.
	if ( m_Snapshots.Count() >= SHRT_MAX )
	{
		Error( "ShaderAPIDX12: exhausted %d unique state snapshots; material handles must be invalidated before ClearSnapshots "
			"(VS '%s' static %d, PS '%s' static %d, vertex usage 0x%llx)\n",
			m_Snapshots.Count(), snapshot.vertexShaderName.c_str(), snapshot.staticVertexIndex,
			snapshot.pixelShaderName.c_str(), snapshot.staticPixelIndex, static_cast<unsigned long long>( snapshot.usage ) );
		Plat_ExitProcess( EXIT_FAILURE );
	}
	const int index = m_Snapshots.AddToTail( snapshot );
	const StateSnapshot_t id = static_cast<StateSnapshot_t>( index );
	m_SnapshotIndex.Insert( SnapshotKey{ key.fingerprint, &m_Snapshots[index] }, id );
	return id;
}

//-----------------------------------------------------------------------------
// Purpose: Binds a material; switching within one material page keeps buffered primitives
//-----------------------------------------------------------------------------
void CShaderAPIDX12::Bind( IMaterial *pMaterial )
{
	if ( m_pBoundMaterial == pMaterial )
		return;
	// The host may have already destroyed the previous borrowed material (including
	// client-owned wrappers). Never ask it for page state during a subsequent bind.
	IMaterial *pMaterialPage = pMaterial && pMaterial->InMaterialPage() ? pMaterial->GetMaterialPage() : nullptr;
	if ( !pMaterialPage || pMaterialPage != m_pBoundMaterialPage )
		FlushBufferedPrimitives();
	const bool bLodBiasEligible = IsUpscalerLodBiasMaterialEligible( pMaterial );
	if ( bLodBiasEligible != m_bUpscalerLodBiasMaterialEligible )
	{
		m_bUpscalerLodBiasMaterialEligible = bLodBiasEligible;
		m_bUpscalerLodBiasDrawEligible = bLodBiasEligible;
		++m_nTextureStateEpoch;
	}
	m_pBoundMaterial = pMaterial;
	m_pBoundMaterialPage = pMaterialPage;
}

void CShaderAPIDX12::FlushBufferedPrimitives()
{
	if ( m_pShaderUtil )
		m_pShaderUtil->OnFlushBufferedPrimitives();
}

IMesh *CShaderAPIDX12::GetDynamicMesh( IMaterial *material, int skinBoneCount, bool buffered, IMesh *vertexOverride, IMesh *indexOverride )
{
	return GetDynamicMeshEx( material, 0, skinBoneCount, buffered, vertexOverride, indexOverride );
}

//-----------------------------------------------------------------------------
// Purpose: Returns a dynamic mesh for the material's (or requested) vertex format
//-----------------------------------------------------------------------------
IMesh *CShaderAPIDX12::GetDynamicMeshEx( IMaterial *material, VertexFormat_t requestedFormat, int skinBoneCount, bool buffered, IMesh *vertexOverride, IMesh *indexOverride )
{
	if ( material )
		Bind( material );
	IMaterial *effectiveMaterial = material ? material : m_pBoundMaterial;
	if ( skinBoneCount < 0 || skinBoneCount > 4 )
	{
		Warning( "ShaderAPIDX12: unsupported dynamic mesh skin bone count %d\n", skinBoneCount );
		return nullptr;
	}
	VertexFormat_t format = vertexOverride ? vertexOverride->GetVertexFormat() : ( requestedFormat ? requestedFormat : ( effectiveMaterial ? effectiveMaterial->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED : 0 ) );
	if ( !vertexOverride )
	{
		skinBoneCount = MAX( skinBoneCount, NumBoneWeights( format ) );
		format &= ~VERTEX_BONE_WEIGHT_MASK;
		if ( skinBoneCount > 0 )
			format |= VERTEX_BONEWEIGHT( 2 ) | VERTEX_BONE_INDEX;
	}
	// A material whose shader snapshotted no pass reports vertex format 0
	// (e.g. debug/debugtranslucentsinglecolor). The queued material system calls
	// through the returned mesh without a null check, so fall back to a position-only
	// layout; absent builder fields go to dummy storage and the material draws nothing.
	if ( !vertexOverride && !VertexFormatSizeDX12( format ) )
		format |= VERTEX_POSITION;
	if ( !VertexFormatSizeDX12( format ) )
	{
		Warning( "ShaderAPIDX12: dynamic mesh vertex override has no vertex layout\n" );
		return nullptr;
	}
	m_nBoneCount = skinBoneCount;
	m_nMotionBoneRows = MAX( m_nMotionBoneRows, MAX( 1, m_nBoneCount ) );
	(void)buffered;
	CMeshDX12 *vertexSource = vertexOverride ? static_cast<CMeshDX12 *>( vertexOverride )->VertexSourceMesh() : nullptr;
	CMeshDX12 *indexSource = indexOverride ? static_cast<CMeshDX12 *>( indexOverride )->IndexSourceMesh() : nullptr;
	CMeshDX12 *selected = nullptr;
	for ( CMeshDX12 *candidate : m_DynamicMeshes )
	{
		if ( candidate == vertexOverride || candidate == indexOverride || candidate == m_pRenderMesh || candidate == vertexSource || candidate == indexSource || candidate->Vertices().GetVertexFormat() != format )
			continue;
		if ( m_pRenderMesh && m_pRenderMesh->DependsOn( candidate ) )
			continue;
		selected = candidate;
		break;
	}
	if ( !selected )
	{
		selected = new CMeshDX12( format, 65536, true, []( void *context, CMeshDX12 *draw, int first, int count, const CPrimList *more, int moreCount )
		    {
			    static_cast<CShaderAPIDX12 *>( context )->DrawMaterialMesh( draw, first, count, more, moreCount );
		    },
		    this );
		m_DynamicMeshes.AddToTail( selected );
	}
	if ( !selected->OverrideBuffers( vertexSource, indexSource ) )
	{
		Warning( "ShaderAPIDX12: cyclic dynamic mesh override\n" );
		return nullptr;
	}
	return selected;
}

//-----------------------------------------------------------------------------
// Snapshot queries
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::IsTranslucent( StateSnapshot_t id ) const
{
	return id >= 0 && id < (StateSnapshot_t)m_Snapshots.Count() ? m_Snapshots[id].translucent : false;
}

bool CShaderAPIDX12::IsAlphaTested( StateSnapshot_t id ) const
{
	return id >= 0 && id < (StateSnapshot_t)m_Snapshots.Count() ? m_Snapshots[id].alphaTest : false;
}

bool CShaderAPIDX12::UsesVertexAndPixelShaders( StateSnapshot_t id ) const
{
	return id >= 0 && id < (StateSnapshot_t)m_Snapshots.Count() ? m_Snapshots[id].shaders : false;
}

bool CShaderAPIDX12::IsDepthWriteEnabled( StateSnapshot_t id ) const
{
	return id >= 0 && id < (StateSnapshot_t)m_Snapshots.Count() ? m_Snapshots[id].depthWrite : true;
}

VertexFormat_t CShaderAPIDX12::ComputeVertexFormat( int count, StateSnapshot_t *ids ) const
{
	return ComputeVertexUsage( count, ids );
}

//-----------------------------------------------------------------------------
// Purpose: Union of the vertex usages of the given snapshots (max bone weights / user data / texcoord sizes)
//-----------------------------------------------------------------------------
VertexFormat_t CShaderAPIDX12::ComputeVertexUsage( int count, StateSnapshot_t *ids ) const
{
	if ( count <= 0 || !ids )
		return 0;
	VertexFormat_t flags = 0;
	int boneWeights = 0, userData = 0, coordinates[VERTEX_MAX_TEXTURE_COORDINATES] = {};
	bool compressed = false, uncompressed = false;
	for ( int i = 0; i < count; ++i )
	{
		if ( ids[i] < 0 || static_cast<size_t>( ids[i] ) >= m_Snapshots.Count() )
			continue;
		VertexFormat_t format = m_Snapshots[ids[i]].usage;
		flags |= VertexFlags( format );
		boneWeights = MAX( boneWeights, NumBoneWeights( format ) );
		userData = MAX( userData, UserDataSize( format ) );
		for ( int j = 0; j < VERTEX_MAX_TEXTURE_COORDINATES; ++j )
		{
			const int nCoordinateSize = TexCoordSize( j, format );
			coordinates[j] = MAX( coordinates[j], nCoordinateSize );
		}
		compressed |= ( format & VERTEX_FORMAT_COMPRESSED ) != 0;
		uncompressed |= ( format & VERTEX_FORMAT_COMPRESSED ) == 0;
	}
	if ( compressed && uncompressed )
		flags &= ~VERTEX_FORMAT_COMPRESSED;
	VertexFormat_t result = flags | VERTEX_BONEWEIGHT( boneWeights ) | VERTEX_USERDATA_SIZE( userData );
	for ( int j = 0; j < VERTEX_MAX_TEXTURE_COORDINATES; ++j )
		result |= VERTEX_TEXCOORD_SIZE( j, coordinates[j] );
	return result;
}

//-----------------------------------------------------------------------------
// Purpose: Activates a snapshot; named shaders are re-resolved lazily when their identity changed
//-----------------------------------------------------------------------------
void CShaderAPIDX12::BeginPass( StateSnapshot_t snapshot )
{
	ZoneNamedN( beginPass, "DX12 BeginPass", DX12_DRAW_ZONES_ACTIVE );
	if ( snapshot < 0 || snapshot >= static_cast<StateSnapshot_t>( m_Snapshots.Count() ) )
		return;
	if ( m_hActiveSnapshotId != snapshot )
	{
		const Snapshot &next = m_Snapshots[snapshot];
		m_bFogDirty |= m_ActiveSnapshot.fogMode != next.fogMode || m_ActiveSnapshot.fogGammaDisabled != next.fogGammaDisabled;
		m_bNamedVertexShaderDirty |= m_ActiveSnapshot.vertexShaderName != next.vertexShaderName || m_ActiveSnapshot.staticVertexIndex != next.staticVertexIndex;
		m_bNamedPixelShaderDirty |= m_ActiveSnapshot.pixelShaderName != next.pixelShaderName || m_ActiveSnapshot.staticPixelIndex != next.staticPixelIndex;
		m_ActiveSnapshot = next;
		m_hActiveSnapshotId = snapshot;
	}
	if ( m_ActiveSnapshot.vertexShaderName.empty() )
	{
		m_hBoundVS = VERTEX_SHADER_HANDLE_INVALID;
		m_bBoundVertexShaderIsNamed = m_bNamedVertexShaderDirty = false;
		m_BoundNamedCombos[0] = nullptr;
	}
	else
		m_bNamedVertexShaderDirty |= !m_bBoundVertexShaderIsNamed;
	if ( m_ActiveSnapshot.pixelShaderName.empty() )
	{
		m_hBoundPS = PIXEL_SHADER_HANDLE_INVALID;
		m_bBoundPixelShaderIsNamed = m_bNamedPixelShaderDirty = false;
		m_BoundNamedCombos[1] = nullptr;
	}
	else
		m_bNamedPixelShaderDirty |= !m_bBoundPixelShaderIsNamed;
}

void CShaderAPIDX12::RenderPass( int nPass, int nPassCount )
{
	if ( !m_pRenderMesh || nPass < 0 || nPass >= nPassCount )
		return;
	DrawMesh( m_pRenderMesh, m_nRenderFirstIndex, m_nRenderIndexCount );
	for ( int i = 0; i < m_nRenderMore; ++i )
		DrawMesh( m_pRenderMesh, m_pRenderMore[i].m_FirstIndex, m_pRenderMore[i].m_NumIndices );
}

void CShaderAPIDX12::SetNumBoneWeights( int numBones )
{
	m_nBoneCount = clamp( numBones, 0, NUM_MODEL_TRANSFORMS );
	m_nMotionBoneRows = MAX( 1, m_nBoneCount );
}

void CShaderAPIDX12::SetLight( int number, const LightDesc_t &light )
{
	if ( number < 0 || number >= static_cast<int>( ARRAYSIZE( m_Lights ) ) )
		return;
	m_Lights[number] = light;
	m_bLightingDirty = true;
}

void CShaderAPIDX12::SetLightingOrigin( Vector origin )
{
	m_LightingOrigin = origin;
}

void CShaderAPIDX12::SetAmbientLight( float r, float g, float b )
{
	if ( m_AmbientLight.x != r || m_AmbientLight.y != g || m_AmbientLight.z != b )
	{
		m_AmbientLight.Init( r, g, b );
		++m_nFixedVSVersion;
	}
}

//-----------------------------------------------------------------------------
// Purpose: Stores the ambient cube used by the fixed-function and vertex-lit constants
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetAmbientLightCube( Vector4D cube[6] )
{
	if ( !cube )
		return;
	bool changed = false;
	for ( int i = 0; i < 6; ++i )
		if ( memcmp( cube[i].Base(), m_AmbientCube[i], 4 * sizeof( float ) ) )
		{
			memcpy( m_AmbientCube[i], cube[i].Base(), 4 * sizeof( float ) );
			changed = true;
		}
	if ( changed )
		++m_nFixedVSVersion;
}

void CShaderAPIDX12::ShadeMode( ShaderShadeMode_t mode )
{
	m_ShadeMode = mode;
}

void CShaderAPIDX12::CullMode( MaterialCullMode_t mode )
{
	m_CullMode = mode;
}

void CShaderAPIDX12::ForceDepthFuncEquals( bool enable )
{
	m_bForceDepthEquals = enable;
}

void CShaderAPIDX12::OverrideDepthEnable( bool enable, bool depthEnable )
{
	m_bOverrideDepthEnable = enable;
	m_bOverrideDepthValue = depthEnable;
}

void CShaderAPIDX12::SetHeightClipZ( float z )
{
	m_flHeightClipZ = z;
}

void CShaderAPIDX12::SetHeightClipMode( enum MaterialHeightClipMode_t heightClipMode )
{
	m_HeightClipMode = heightClipMode;
}

void CShaderAPIDX12::SetClipPlane( int index, const float *pPlane )
{
	if ( index < 0 || index >= static_cast<int>( ARRAYSIZE( m_WorldClipPlanes ) ) || !pPlane )
		return;
	SetFloat4DX12( m_WorldClipPlanes[index], pPlane[0], pPlane[1], pPlane[2], -pPlane[3] );
}

void CShaderAPIDX12::EnableClipPlane( int index, bool bEnable )
{
	if ( index < 0 || index >= static_cast<int>( ARRAYSIZE( m_WorldClipPlanes ) ) )
		return;
	const uint32_t bit = 1u << index;
	if ( bEnable )
		m_nClipPlaneMask |= bit;
	else
		m_nClipPlaneMask &= ~bit;
}

void CShaderAPIDX12::SetSkinningMatrices()
{
	m_nMaxBoneLoaded = MAX( m_nMaxBoneLoaded, MAX( 0, m_nBoneCount - 1 ) );
	m_nMotionBoneRows = MAX( m_nMotionBoneRows, MAX( 1, m_nBoneCount ) );
	m_bTransformsDirty = true;
	CommitTransforms();
}

//-----------------------------------------------------------------------------
// Frame boundaries and submission
//-----------------------------------------------------------------------------
void CShaderAPIDX12::FlushHardware()
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 FlushHardware", DX12_ZONES_ACTIVE );
	++m_nFrameFlushCount;
	++m_DrawStats.hardwareFlushes;
	if ( m_pDevice && m_pDevice->IsRecordingOwner() && m_pDevice->CommandList() )
	{
		ProcessPendingTextureDeletes();
		m_pDevice->Submit( false );
		m_Pipeline.Reclaim( m_pDevice->CompletedFenceValue() );
	}
}

void CShaderAPIDX12::BeginFrame()
{
	if ( m_pDevice && m_pDevice->IsRecordingOwner() )
		BeginRenderAllocFrame();
	++m_nFrameCounter;
	ZoneNamedN( ___tracy_scoped_zone, "DX12 BeginFrame", DX12_ZONES_ACTIVE );
	ReleaseIdleSSRResources();
	ProcessPendingTextureDeletes();
	ProcessShaderPrecacheRequests();
	m_nFrameDrawCount = 0;
	m_nFrameFlushCount = 0;
	m_nFrameStartFence = m_pDevice ? m_pDevice->NextFenceValue() : 0;
	m_bDepthPrepassResolved = false;
	m_nFrameSyncCount = 0;
	m_bFrameActive = true;
	if ( m_pDevice )
		m_pDevice->SetGpuTimingEnabled( m_nGpuTimingEnabled != 0 );
	m_Pipeline.BeginUploadFrame( m_nFrameCounter );
	ConsumeUpscalerReplays( false );
	ConsumeFrameGenReplays( false );
	m_UpscalerFrameJitter[0] = m_UpscalerFrameJitter[1] = 0.f;
	if ( m_pDevice && m_pDevice->IsRecordingOwner() && m_pDevice->CommandList() )
	{
		if ( m_UpscalerProbeRequested )
		{
			m_UpscalerProbeRequested = 0;
			ProbeUpscalerCapabilities();
			ProbeUpscalerNrCapability();
		}
		ReleaseIdleUpscaler();
		// Frame generation: sync the device's kind (switches apply at the previous Present's tail), publish the
		// presented count and any provider runtime error, then take over the IShaderAPIDX12 requests.
		CFrameGenDX12 &frameGen = m_pDevice->FrameGen();
		m_FrameGenKind = frameGen.Kind();
		if ( m_pDevice->TakeFrameGenSelectFailure() )
		{
			m_bFrameGenSelectFailed = true;
			m_nFrameGenFailedWidth = m_pDevice->SceneWidth();
			m_nFrameGenFailedHeight = m_pDevice->SceneHeight();
			m_nFrameGenStatus = -2;
			V_strncpy( m_szFrameGenError, frameGen.LastError(), sizeof( m_szFrameGenError ) );
			Warning( "ShaderAPIDX12 framegen: provider selection failed: %s\n", frameGen.LastError() );
		}
		else if ( m_bFrameGenSelectFailed && ( m_nFrameGenFailedWidth != m_pDevice->SceneWidth() || m_nFrameGenFailedHeight != m_pDevice->SceneHeight() ) )
			m_bFrameGenSelectFailed = false; // a size change retries the creation
		m_nFramesShown = m_FrameGenKind != FrameGenKindDX12::None ? static_cast<int>( frameGen.TakePresentedCount() ) : 1;
		if ( frameGen.RuntimeStatus() < 0 && m_nFrameGenStatus > 0 )
		{
			m_nFrameGenStatus = -6;
			m_bFrameGenHistoryGap = true;
		}
		ApplyFrameGenSettings();
	}
}

//-----------------------------------------------------------------------------
// Purpose: Ends the frame: optional -dx12stats report, texture deletions and completed-fence reclamation
//-----------------------------------------------------------------------------
void CShaderAPIDX12::EndFrame()
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 EndFrame", DX12_ZONES_ACTIVE );
	if ( !m_bFrameActive )
		return;
#ifdef TRACY_ENABLE
	if ( TracyIsStarted )
	{
		TracyPlot( "DX12 draws/frame", static_cast<int64_t>( m_nFrameDrawCount ) );
		TracyPlot( "DX12 flushes/frame", static_cast<int64_t>( m_nFrameFlushCount ) );
		TracyPlot( "DX12 forced syncs/frame", static_cast<int64_t>( m_nFrameSyncCount ) );
	}
#endif
	TickTextureUploadReport();
	// -dx12statsframes permits brief captures; ordinary -dx12stats retains its 1000-frame window.
	{
		static const bool s_bStatsEnabled = CommandLine() && CommandLine()->CheckParm( "-dx12stats" );
		static const uint32_t s_nStatsFrames = static_cast<uint32_t>( MAX( 1, CommandLine() ? CommandLine()->ParmValue( "-dx12statsframes", 1000 ) : 1000 ) );
		if ( s_bStatsEnabled && m_pDevice && m_nFrameStartFence )
		{
			const uint64_t frameSubmits = m_pDevice->NextFenceValue() - m_nFrameStartFence;
			m_DrawStats.submits += frameSubmits;
			m_DrawStats.maxFrameSubmits = MAX( m_DrawStats.maxFrameSubmits, frameSubmits );
		}
		if ( s_bStatsEnabled && ++m_nDrawStatsFrames >= s_nStatsFrames )
		{
			if ( m_pDevice && m_pDevice->IsRecordingOwner() )
				PrintRenderAllocStats( m_nDrawStatsFrames );
			const CPipelineCacheDX12::StatsDX12 &p = m_Pipeline.Stats();
			const auto binds = [this]( CCommandRecorderDX12::BindCounter c ) { return m_pDevice ? m_pDevice->TakeBindCount( c ) : 0; };
			const double n = static_cast<double>( m_nDrawStatsFrames );
			if ( m_nNativeComputeDispatches )
			{
				Msg( "ShaderAPIDX12 native compute: %llu dispatches, %llu recording arena growths\n",
					static_cast<unsigned long long>( m_nNativeComputeDispatches ),
					static_cast<unsigned long long>( m_nNativeComputeGrowth ) );
				m_nNativeComputeDispatches = m_nNativeComputeGrowth = 0;
			}
			Msg( "ShaderAPIDX12 stats/frame: draws %.1f memoHits %.1f srvTableHits %.1f srvTableCopies %.1f constHits %.1f constUploads %.1f transientConst %.1f rootCbvSets %.1f rootTableSets %.1f rootSrvSets %.1f shadowDraws %.1f casterInstances %.1f casterInstancedDraws %.1f (continued %.1f)\n",
			    m_DrawStats.draws / n, m_DrawStats.memoHits / n, ( p.srvTableHits + binds( CCommandRecorderDX12::SrvHits ) ) / n, binds( CCommandRecorderDX12::SrvCopies ) / n, p.constantHits / n, p.constantUploads / n, p.transientConstants / n, binds( CCommandRecorderDX12::Cbvs ) / n, binds( CCommandRecorderDX12::Tables ) / n, binds( CCommandRecorderDX12::Srvs ) / n,
			    m_DrawStats.shadowDraws / n, m_DrawStats.casterInstances / n, m_DrawStats.casterInstancedDraws / n, m_DrawStats.casterRunDraws / n );
			Msg( "ShaderAPIDX12 triangles/frame (draws): shadow %.0f (%.0f) prepass %.0f (%.0f) colour %.0f (%.0f) relight %.0f (%.0f) motion+contact %.0f (%.0f)\n",
			    m_DrawStats.passTriangles[0] / n, m_DrawStats.passDraws[0] / n, m_DrawStats.passTriangles[1] / n, m_DrawStats.passDraws[1] / n,
			    m_DrawStats.passTriangles[2] / n, m_DrawStats.passDraws[2] / n, m_DrawStats.passTriangles[3] / n, m_DrawStats.passDraws[3] / n,
			    m_DrawStats.passTriangles[4] / n, m_DrawStats.passDraws[4] / n );
			Msg( "ShaderAPIDX12 frame sync/frame: submits %.2f (max %llu) psoCreates %.2f textureUploadMiB %.2f prepassReadOnlyDraws %.1f prepassNullPS %.1f prepassShaded %.1f motionStaticSkips %.1f psoBinds %.1f rootSigBinds %.1f heapBinds %.1f\n",
			    m_DrawStats.submits / n, static_cast<unsigned long long>( m_DrawStats.maxFrameSubmits ), m_Pipeline.TakeCreatedPipelines() / n,
			    m_DrawStats.textureUploadBytes / n / ( 1024.0 * 1024.0 ), m_DrawStats.prepassReadOnlyDraws / n,
			    m_DrawStats.prepassNullPSDraws / n, m_DrawStats.prepassShadedDraws / n, m_DrawStats.motionStaticSkips / n,
			    ( p.pipelineBinds + binds( CCommandRecorderDX12::Pipelines ) ) / n, binds( CCommandRecorderDX12::Root ) / n, binds( CCommandRecorderDX12::Heaps ) / n );
			if ( m_DrawStats.prepassPropReplays || m_DrawStats.prepassPropCaptures || m_DrawStats.prepassPropMisses )
				Msg( "ShaderAPIDX12 prop prepass/frame: replayedDraws %.1f captures %.2f misses %.2f | verify differences geometry %llu state %llu matrix %llu vertexBlock %llu | slots replayable %u, not: shader %u proxy %u skinned %u mesh %u lights %u eye %u ambient %u\n",
				    m_DrawStats.prepassPropReplays / n, m_DrawStats.prepassPropCaptures / n, m_DrawStats.prepassPropMisses / n,
				    static_cast<unsigned long long>( m_DrawStats.prepassPropMismatches[0] ), static_cast<unsigned long long>( m_DrawStats.prepassPropMismatches[1] ),
				    static_cast<unsigned long long>( m_DrawStats.prepassPropMismatches[2] ), static_cast<unsigned long long>( m_DrawStats.prepassPropMismatches[3] ),
				    m_PropPrepass.reasons[0], m_PropPrepass.reasons[1], m_PropPrepass.reasons[2], m_PropPrepass.reasons[3], m_PropPrepass.reasons[4], m_PropPrepass.reasons[5], m_PropPrepass.reasons[6], m_PropPrepass.reasons[7] );
			if ( m_DrawStats.replayRunDraws || m_DrawStats.replayRunMismatches )
				Msg( "ShaderAPIDX12 prop replay fast path/frame: continued draws %.1f | verify differences %llu\n", m_DrawStats.replayRunDraws / n,
				    static_cast<unsigned long long>( m_DrawStats.replayRunMismatches ) );
			if ( m_DrawStats.prepassPropInstancedDraws )
				Msg( "ShaderAPIDX12 prop replay instanced/frame: draws %.1f instances %.1f\n", m_DrawStats.prepassPropInstancedDraws / n, m_DrawStats.prepassPropInstances / n );
			if ( m_DrawStats.casterReplays || m_DrawStats.casterReplayMisses )
				Msg( "ShaderAPIDX12 shadow caster reuse/frame: replayed draws %.1f misses %.2f\n", m_DrawStats.casterReplays / n, m_DrawStats.casterReplayMisses / n );
			if ( m_Retained.drawn || m_Retained.misses )
			{
				Msg( "ShaderAPIDX12 retained shadow casters/frame: strips %.1f triangles %.0f misses %.2f | lists %d templates 0x%x\n", m_Retained.drawn / n,
					m_Retained.triangles / n, m_Retained.misses / n, m_Retained.lists.Count(), RetainedCasterTemplates() );
				m_Retained.drawn = m_Retained.triangles = m_Retained.misses = 0;
			}
			if ( m_DrawStats.prepassPropLodDraws )
				Msg( "ShaderAPIDX12 prop LOD/frame: draws %.1f triangles %.0f -> %.0f\n", m_DrawStats.prepassPropLodDraws / n,
				    m_DrawStats.prepassPropLodTriangles[0] / n, m_DrawStats.prepassPropLodTriangles[1] / n );
			Msg( "ShaderAPIDX12 upload pool: pages %llu capacityBytes %llu bufferBytes %llu | window allocations %llu alignedBytes %llu peakFrameAlignedBytes %llu newPages %llu trimmedPages %llu trimmedBufferBytes %llu | newestFrame allocations %llu alignedBytes %llu newPages %llu\n",
			    static_cast<unsigned long long>( p.uploadPoolPages ), static_cast<unsigned long long>( p.uploadPoolCapacityBytes ), static_cast<unsigned long long>( p.uploadPoolBufferBytes ),
			    static_cast<unsigned long long>( p.uploadAllocations ), static_cast<unsigned long long>( p.uploadBytes ), static_cast<unsigned long long>( p.uploadPeakFrameBytes ),
			    static_cast<unsigned long long>( p.uploadPagesCreated ), static_cast<unsigned long long>( p.uploadPagesTrimmed ), static_cast<unsigned long long>( p.uploadBufferBytesTrimmed ),
			    static_cast<unsigned long long>( p.uploadFrameAllocations ), static_cast<unsigned long long>( p.uploadFrameBytes ), static_cast<unsigned long long>( p.uploadFramePagesCreated ) );
			Msg( "ShaderAPIDX12 barriers/frame: %.1f | hardwareFlushes %.2f forcedSyncs %.2f occlusionFlushes %.2f samplerStalls %.2f | samplerTables created %.1f recycled %.1f cached %d\n",
			    ( m_pDevice ? m_pDevice->RecordedBarriers() - m_nBarrierStatsBase : 0 ) / n,
			    m_DrawStats.hardwareFlushes / n, m_DrawStats.forcedSyncs / n, m_DrawStats.occlusionFlushes / n, m_DrawStats.samplerStalls / n,
			    ( m_Pipeline.Bindings().SamplerTablesCreated() - m_nSamplerTablesCreatedBase ) / n,
			    ( m_Pipeline.Bindings().SamplerTablesRecycled() - m_nSamplerTablesRecycledBase ) / n, m_Pipeline.Bindings().SamplerTablesCached() );
			m_nSamplerTablesCreatedBase = m_Pipeline.Bindings().SamplerTablesCreated();
			m_nSamplerTablesRecycledBase = m_Pipeline.Bindings().SamplerTablesRecycled();
			m_nBarrierStatsBase = m_pDevice ? m_pDevice->RecordedBarriers() : 0;
			CShaderDeviceDX12::GpuEventStatsDX12 gpuEvents;
			const bool bGpuEvents = m_pDevice && m_pDevice->ConsumeGpuEventStats( gpuEvents );
			double gpuMs = 0.0;
			uint32_t gpuFrames = 0;
			if ( m_pDevice && m_pDevice->ConsumeGpuTime( gpuMs, gpuFrames ) )
				Msg( "ShaderAPIDX12 GPU frame time: %.3f ms (%u frames)\n", gpuMs, gpuFrames );
			if ( bGpuEvents )
			{
				for ( uint32_t i = 1; i < gpuEvents.count; ++i )
				{
					CShaderDeviceDX12::GpuEventStatDX12 item = gpuEvents.events[i];
					uint32_t j = i;
					while ( j && gpuEvents.events[j - 1].msPerFrame < item.msPerFrame )
					{
						gpuEvents.events[j] = gpuEvents.events[j - 1];
						--j;
					}
					gpuEvents.events[j] = item;
				}
				Msg( "ShaderAPIDX12 GPU events covered: %.3f ms/frame (%u frames)\n", gpuEvents.coveredMsPerFrame, gpuEvents.presentedFrames );
				Msg( "ShaderAPIDX12 GPU event samples: available %u completed %llu skipped %llu overflow %llu invalid %llu scopeErrors %llu pending %u\n",
					gpuEvents.available ? 1u : 0u,
					static_cast<unsigned long long>( gpuEvents.completedSpans ), static_cast<unsigned long long>( gpuEvents.skippedSpans ),
					static_cast<unsigned long long>( gpuEvents.overflowSpans ), static_cast<unsigned long long>( gpuEvents.invalidSpans ),
					static_cast<unsigned long long>( gpuEvents.scopeErrors ), gpuEvents.pendingSpans );
				for ( uint32_t i = 0; i < gpuEvents.count; ++i )
					Msg( "ShaderAPIDX12 GPU event %s: %.3f ms/frame (%.2f/frame)\n", gpuEvents.events[i].name, gpuEvents.events[i].msPerFrame, gpuEvents.events[i].countPerFrame );
			}
			CShaderDeviceDX12::GpuStageStatsDX12 stages;
			if ( m_pDevice && m_pDevice->ConsumeGpuStageStats( stages ) )
			{
				Msg( "ShaderAPIDX12 GPU stages ms/presented frame: receiverRendering(includes ordinary/baked work) %.3f shadowDepth %.3f depthRectRestores %.3f other %.3f (%u frames)\n",
				    stages.msPerPresentedFrame[CShaderDeviceDX12::GpuReceiverRendering], stages.msPerPresentedFrame[CShaderDeviceDX12::GpuShadowDepth],
				    stages.msPerPresentedFrame[CShaderDeviceDX12::GpuDepthRectRestore], stages.msPerPresentedFrame[CShaderDeviceDX12::GpuOther], stages.presentedFrames );
				Msg( "ShaderAPIDX12 GPU stage samples: available %u completed %llu skipped %llu overflow %llu invalid %llu scopeErrors %llu pending %u totalSkippedLists %llu\n",
				    stages.available ? 1u : 0u, static_cast<unsigned long long>( stages.completedSpans ), static_cast<unsigned long long>( stages.skippedSpans ),
				    static_cast<unsigned long long>( stages.overflowSpans ), static_cast<unsigned long long>( stages.invalidSpans ),
				    static_cast<unsigned long long>( stages.scopeErrors ), stages.pendingSpans, static_cast<unsigned long long>( stages.totalSkippedLists ) );
				Msg( "ShaderAPIDX12 GPU stage pipeline/presented frame: receiverRendering psInvocations %.1f cInvocations %.1f cPrimitives %.1f shadowDepth psInvocations %.1f cInvocations %.1f cPrimitives %.1f depthRectRestores psInvocations %.1f cInvocations %.1f cPrimitives %.1f other psInvocations %.1f cInvocations %.1f cPrimitives %.1f (%u frames)\n",
				    stages.psInvocationsPerPresentedFrame[CShaderDeviceDX12::GpuReceiverRendering], stages.cInvocationsPerPresentedFrame[CShaderDeviceDX12::GpuReceiverRendering], stages.cPrimitivesPerPresentedFrame[CShaderDeviceDX12::GpuReceiverRendering],
				    stages.psInvocationsPerPresentedFrame[CShaderDeviceDX12::GpuShadowDepth], stages.cInvocationsPerPresentedFrame[CShaderDeviceDX12::GpuShadowDepth], stages.cPrimitivesPerPresentedFrame[CShaderDeviceDX12::GpuShadowDepth],
				    stages.psInvocationsPerPresentedFrame[CShaderDeviceDX12::GpuDepthRectRestore], stages.cInvocationsPerPresentedFrame[CShaderDeviceDX12::GpuDepthRectRestore], stages.cPrimitivesPerPresentedFrame[CShaderDeviceDX12::GpuDepthRectRestore],
				    stages.psInvocationsPerPresentedFrame[CShaderDeviceDX12::GpuOther], stages.cInvocationsPerPresentedFrame[CShaderDeviceDX12::GpuOther], stages.cPrimitivesPerPresentedFrame[CShaderDeviceDX12::GpuOther], stages.presentedFrames );
				Msg( "ShaderAPIDX12 GPU stage pipeline samples: available %u completed %llu skipped %llu overflow %llu invalid %llu pending %u\n",
				    stages.pipelineAvailable ? 1u : 0u, static_cast<unsigned long long>( stages.pipelineCompletedSpans ), static_cast<unsigned long long>( stages.pipelineSkippedSpans ),
				    static_cast<unsigned long long>( stages.pipelineOverflowSpans ), static_cast<unsigned long long>( stages.pipelineInvalidSpans ), stages.pipelineAvailable ? stages.pendingSpans : 0u );
				for ( uint32_t view = 0; view < CShaderDeviceDX12::kGpuReceiverViewBuckets; ++view )
				{
					const CShaderDeviceDX12::GpuReceiverViewStatsDX12 &receiver = stages.receiverViews[view];
					if ( !receiver.seen )
						continue;
					Msg( "ShaderAPIDX12 receiver view %u %dx%d%s%s: lit ms %.3f ps %.1f draws %.3f | other ms %.3f ps %.1f draws %.3f (%u frames)\n",
					    view, receiver.width, receiver.height, receiver.mixedViewport ? "(mixed)" : "",
					    view == 0 ? "(outside)" : view > CShaderDeviceDX12::kGpuReceiverMaxViews ? "(overflow)" : "",
					    receiver.ms[1], receiver.psInvocations[1], receiver.draws[1],
					    receiver.ms[0], receiver.psInvocations[0], receiver.draws[0], stages.presentedFrames );
				}
				Msg( "ShaderAPIDX12 receiver view samples: viewOverflow %llu scopeErrors %llu skippedDraws %llu (stage skipped/overflow/invalid above)\n",
				    static_cast<unsigned long long>( stages.receiverViewOverflow ), static_cast<unsigned long long>( stages.receiverScopeErrors ),
				    static_cast<unsigned long long>( stages.receiverSkippedDraws ) );
			}
			m_DrawStats = {};
			m_Pipeline.ResetStats();
			m_nDrawStatsFrames = 0;
		}
	}
	if ( m_pDevice && m_nGpuTimingEnabled )
	{
		ShaderAPIDX12GpuTiming_t timing;
		if ( m_pDevice->ConsumeGpuTimingOverlay( timing ) )
		{
			AUTO_LOCK( m_GpuTimingMutex );
			m_GpuTimingSnapshot = timing;
		}
	}
	ProcessPendingTextureDeletes();
	if ( m_pDevice )
		m_Pipeline.Reclaim( m_pDevice->CompletedFenceValue() );
	m_bFrameActive = false;
}

//-----------------------------------------------------------------------------
// Selection mode
//-----------------------------------------------------------------------------
int CShaderAPIDX12::SelectionMode( bool enabled )
{
	return m_Selection.SetMode( enabled );
}

void CShaderAPIDX12::SelectionBuffer( unsigned int *buffer, int words )
{
	m_Selection.SetBuffer( buffer, words );
}

void CShaderAPIDX12::ClearSelectionNames()
{
	m_Selection.ClearNames();
}

void CShaderAPIDX12::LoadSelectionName( int name )
{
	m_Selection.LoadName( static_cast<unsigned int>( name ) );
}

void CShaderAPIDX12::PushSelectionName( int name )
{
	m_Selection.PushName( static_cast<unsigned int>( name ) );
}

void CShaderAPIDX12::PopSelectionName()
{
	m_Selection.PopName();
}

void CShaderAPIDX12::ForceHardwareSync()
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 ForceHardwareSync", DX12_ZONES_ACTIVE );
	++m_nFrameSyncCount;
	++m_DrawStats.forcedSyncs;
	if ( m_pDevice && m_pDevice->IsRecordingOwner() && m_pDevice->CommandList() )
	{
		ProcessPendingTextureDeletes();
		m_pDevice->SubmitFrameSync();
		m_Pipeline.Reclaim( m_pDevice->CompletedFenceValue() );
	}
}

//-----------------------------------------------------------------------------
// Purpose: Drops every snapshot and the generated fixed-function records built for them
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ClearSnapshots()
{
	for ( uint32_t entry = m_FixedShaders.FirstInorder(); entry != m_FixedShaders.InvalidIndex(); entry = m_FixedShaders.NextInorder( entry ) )
	{
		RetireShaderPipelines( m_FixedShaders[entry] );
		delete m_FixedShaders[entry];
	}
	m_FixedShaders.RemoveAll();
	m_SnapshotIndex.RemoveAll();
	m_Snapshots.RemoveAll();
	InvalidatePropPrepass();
	m_ActiveSnapshot = Snapshot{};
	m_hActiveSnapshotId = static_cast<StateSnapshot_t>( -1 );
	m_bFogDirty = true;
	m_nPixelFogRegister = -1;
	++m_nNamedResolveEpoch;
	++m_nPipelineMemoEpoch;
}

//-----------------------------------------------------------------------------
// Scene fog
//-----------------------------------------------------------------------------
void CShaderAPIDX12::FogStart( float start )
{
	if ( m_flFogStart != start )
	{
		m_flFogStart = start;
		m_bFogDirty = true;
	}
}

void CShaderAPIDX12::FogEnd( float end )
{
	if ( m_flFogEnd != end )
	{
		m_flFogEnd = end;
		m_bFogDirty = true;
	}
}

void CShaderAPIDX12::SetFogZ( float height )
{
	if ( m_flFogZ != height )
	{
		m_flFogZ = height;
		m_bFogDirty = true;
	}
}

void CShaderAPIDX12::SceneFogColor3ub( unsigned char r, unsigned char g, unsigned char b )
{
	if ( m_FogColor[0] != r || m_FogColor[1] != g || m_FogColor[2] != b )
	{
		m_FogColor[0] = r;
		m_FogColor[1] = g;
		m_FogColor[2] = b;
		m_bFogDirty = true;
	}
}

void CShaderAPIDX12::SceneFogMode( MaterialFogMode_t mode )
{
	if ( m_FogMode != mode )
	{
		m_FogMode = mode;
		m_bFogDirty = true;
	}
}

bool CShaderAPIDX12::CanDownloadTextures() const
{
	return true;
}

void CShaderAPIDX12::ResetRenderState( bool bFullReset )
{
	if ( bFullReset )
		ResetNativeState();
}

int CShaderAPIDX12::GetCurrentDynamicVBSize( void )
{
	return DYNAMIC_VERTEX_BUFFER_MEMORY;
}

void CShaderAPIDX12::DestroyVertexBuffers( bool )
{
	for ( VertexBindingDX12 &binding : m_BoundVertexBuffers )
		binding = VertexBindingDX12{};
	m_pBoundIndexBuffer = nullptr;
	m_nBoundIndexOffset = 0;
}

//-----------------------------------------------------------------------------
// Purpose: Sets the anisotropy level; prepared samplers are rebuilt on change
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetAnisotropicLevel( int nAnisotropyLevel )
{
	const int level = MAX( 1, MIN( 16, nAnisotropyLevel ) );
	if ( level != m_nAnisotropy )
	{
		m_nAnisotropy = level;
		for ( PreparedTextureSlot &slot : m_PreparedTextureSlots )
			slot.valid = false;
		++m_nTextureStateEpoch;
		m_bTextureSetValid = false;
	}
}

void CShaderAPIDX12::SyncToken( const char *pToken )
{
}

void CShaderAPIDX12::SetStandardVertexShaderConstants( float overbright )
{
	const float math[4] = { 0.f, 1.f, 2.f, .5f };
	const float gamma[4] = { 1.f / GAMMA, overbright, 1.f / 3.f, 1.f / overbright };
	const float flex[4] = { 0.f, 0.f, 0.f, 0.f };
	SetVertexShaderConstant( VERTEX_SHADER_MATH_CONSTANTS0, math, 1 );
	SetVertexShaderConstant( VERTEX_SHADER_MATH_CONSTANTS1, gamma, 1 );
	SetVertexShaderConstant( VERTEX_SHADER_FLEXSCALE, flex, 1 );
}

// A heap slot may be reused on this one direct queue: each End/Resolve precedes its next Begin
// in queue order. Readback slots cannot be reused until their fence completed and their result
// was accumulated (or explicitly abandoned by a new logical Begin).
void CShaderAPIDX12::CollectOcclusionQuerySegments( OcclusionQueryDX12 *query, uint64_t completed )
{
	for ( OcclusionQueryDX12::Segment *segment : query->segments )
	{
		if ( segment == query->nativeActive || !segment->fence || completed < segment->fence )
			continue;
		if ( segment->inResult && !query->error )
		{
			uint64_t value = 0;
			void *mapped = nullptr;
			const SIZE_T offset = static_cast<SIZE_T>( segment->offset );
			const D3D12_RANGE readRange{ offset, offset + sizeof( value ) };
			if ( FAILED( segment->readback->Map( 0, &readRange, &mapped ) ) || !mapped )
				query->error = true;
			else
			{
				memcpy( &value, static_cast<const unsigned char *>( mapped ) + offset, sizeof( value ) );
				const D3D12_RANGE writtenRange{ 0, 0 };
				segment->readback->Unmap( 0, &writtenRange );
				// Saturate the public result without overflowing, regardless of the number of splits.
				query->pixels += value > INT_MAX - query->pixels ? INT_MAX - query->pixels : value;
			}
		}
		segment->inResult = false;
		segment->fence = 0;
	}
}

bool CShaderAPIDX12::BeginOcclusionQuerySegment( OcclusionQueryDX12 *query )
{
	Assert( !query->nativeActive );
	CollectOcclusionQuerySegments( query, m_pDevice->CompletedFenceValue() );
	if ( query->error )
		return false;
	OcclusionQueryDX12::Segment *available = nullptr;
	for ( OcclusionQueryDX12::Segment *segment : query->segments )
		if ( !segment->fence )
		{
			available = segment;
			break;
		}
	if ( !available )
	{
		if ( !AddOcclusionQuerySegment( query ) )
		{
			query->error = true;
			return false;
		}
		available = query->segments.Tail();
	}
	available->fence = m_pDevice->NextFenceValue();
	available->inResult = true;
	query->lastUseFence = available->fence;
	query->nativeActive = available;
	// Retain at Begin, not End: destruction/teardown may discard the logical result while
	// CPU replay or the GPU still references the heap. Both objects outlive this recording.
	m_pDevice->RetainResource( query->heap.Get() );
	m_pDevice->RetainResource( available->readback.Get() );
	m_pDevice->CommandList()->BeginQuery( query->heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0 );
	return true;
}

void CShaderAPIDX12::EndOcclusionQuerySegment( OcclusionQueryDX12 *query )
{
	if ( !query->nativeActive )
		return;
	CCommandRecorderDX12 *list = m_pDevice->CommandList();
	Assert( list );
	list->EndQuery( query->heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0 );
	list->ResolveQueryData( query->heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, 1,
		query->nativeActive->readback.Get(), query->nativeActive->offset );
	query->resultFence = query->nativeActive->fence;
	query->nativeActive = nullptr;
}

void CShaderAPIDX12::FinishOcclusionQueriesForSubmit()
{
	// Only active handles are visited; no query allocation or full handle scan on the draw/idle-submit path.
	for ( int i = 0; i < m_ActiveOcclusionQueries.Count(); )
	{
		OcclusionQueryDX12 *query = m_ActiveOcclusionQueries[i];
		EndOcclusionQuerySegment( query );
		if ( query->destroyed )
		{
			query->active = false;
			m_ActiveOcclusionQueries.FastRemove( i );
		}
		else
			++i;
	}
}

void CShaderAPIDX12::ResumeOcclusionQueriesAfterSubmit()
{
	for ( OcclusionQueryDX12 *query : m_ActiveOcclusionQueries )
		if ( !query->error )
			BeginOcclusionQuerySegment( query );
}

void CShaderAPIDX12::StopOcclusionQueriesForShutdown()
{
	for ( OcclusionQueryDX12 *query : m_ActiveOcclusionQueries )
	{
		if ( m_pDevice && m_pDevice->CommandList() )
			EndOcclusionQuerySegment( query );
		query->active = false;
		query->error = true;
	}
	m_ActiveOcclusionQueries.RemoveAll();
}

//-----------------------------------------------------------------------------
// Purpose: Creates an occlusion query, first freeing destroyed queries the GPU no longer references
//-----------------------------------------------------------------------------
ShaderAPIOcclusionQuery_t CShaderAPIDX12::CreateOcclusionQueryObject()
{
	const uint64_t completed = m_pDevice ? m_pDevice->CompletedFenceValue() : 0;
	for ( int i = 0; i < m_OcclusionQueries.Count(); )
	{
		OcclusionQueryDX12 *query = m_OcclusionQueries[i];
		if ( query->destroyed && !query->active && completed >= query->lastUseFence )
		{
			RecycleOcclusionQuery( query );
			m_OcclusionQueries.Remove( i );
		}
		else
			++i;
	}
	OcclusionQueryDX12 *pQuery = CreateOcclusionQuery();
	if ( !pQuery )
		return INVALID_SHADERAPI_OCCLUSION_QUERY_HANDLE;
	m_OcclusionQueries.AddToTail( pQuery );
	return reinterpret_cast<ShaderAPIOcclusionQuery_t>( pQuery );
}

//-----------------------------------------------------------------------------
// Occlusion queries: destruction is deferred until the GPU finished with the query
//-----------------------------------------------------------------------------
void CShaderAPIDX12::DestroyOcclusionQueryObject( ShaderAPIOcclusionQuery_t handle )
{
	OcclusionQueryDX12 *query = reinterpret_cast<OcclusionQueryDX12 *>( handle );
	if ( !query )
		return;
	for ( OcclusionQueryDX12 *entry : m_OcclusionQueries )
		if ( entry == query )
		{
			query->destroyed = true;
			if ( query->active && m_pDevice && m_pDevice->CommandList() )
			{
				// Even a discarded active query must have a matching native End on this list.
				EndOcclusionQuerySegment( query );
				query->active = false;
				m_ActiveOcclusionQueries.FindAndFastRemove( query );
			}
			query->error = true;
			return;
		}
}

void CShaderAPIDX12::BeginOcclusionQueryDrawing( ShaderAPIOcclusionQuery_t handle )
{
	OcclusionQueryDX12 *query = reinterpret_cast<OcclusionQueryDX12 *>( handle );
	if ( !query || query->destroyed || !m_pDevice || !m_pDevice->CommandList() || query->active )
	{
		if ( query )
			query->error = true;
		return;
	}
	// A new logical Begin abandons the prior result, not the GPU's references to its slots.
	for ( OcclusionQueryDX12::Segment *segment : query->segments )
		segment->inResult = false;
	query->pixels = query->resultFence = 0;
	query->ended = false;
	query->error = false;
	if ( !BeginOcclusionQuerySegment( query ) )
		return;
	query->active = true;
	m_ActiveOcclusionQueries.AddToTail( query );
}

void CShaderAPIDX12::EndOcclusionQueryDrawing( ShaderAPIOcclusionQuery_t handle )
{
	OcclusionQueryDX12 *query = reinterpret_cast<OcclusionQueryDX12 *>( handle );
	if ( !query || query->destroyed || !query->active || !m_pDevice || !m_pDevice->CommandList() )
	{
		if ( query )
			query->error = true;
		return;
	}
	EndOcclusionQuerySegment( query );
	query->active = false;
	query->ended = true;
	m_ActiveOcclusionQueries.FindAndFastRemove( query );
}

//-----------------------------------------------------------------------------
// Purpose: Reads a resolved occlusion result once its fence completed (optionally submitting to get there)
//-----------------------------------------------------------------------------
int CShaderAPIDX12::OcclusionQuery_GetNumPixelsRendered( ShaderAPIOcclusionQuery_t handle, bool flush )
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 OcclusionQueryResult", DX12_ZONES_ACTIVE );
	OcclusionQueryDX12 *query = reinterpret_cast<OcclusionQueryDX12 *>( handle );
	if ( !query || query->destroyed || query->error || !m_pDevice || !m_pDevice->IsInitialized() )
		return OCCLUSION_QUERY_RESULT_ERROR;
	if ( query->active || !query->ended )
		return OCCLUSION_QUERY_RESULT_PENDING;
	if ( m_pDevice->CompletedFenceValue() < query->resultFence )
	{
		if ( flush )
		{
			TracyPlot( "DX12 occlusion flush", static_cast<int64_t>( 1 ) );
			++m_DrawStats.occlusionFlushes;
			if ( m_pDevice->IsRecordingOwner() && m_pDevice->CommandList() )
			{
				ProcessPendingTextureDeletes();
				if ( !m_pDevice->Submit( true ) )
				{
					query->error = true;
					return OCCLUSION_QUERY_RESULT_ERROR;
				}
				m_Pipeline.Reclaim( m_pDevice->CompletedFenceValue() );
			}
		}
		if ( m_pDevice->CompletedFenceValue() < query->resultFence )
			return OCCLUSION_QUERY_RESULT_PENDING;
	}
	CollectOcclusionQuerySegments( query, m_pDevice->CompletedFenceValue() );
	return query->error ? OCCLUSION_QUERY_RESULT_ERROR : static_cast<int>( query->pixels );
}

void CShaderAPIDX12::SetFlashlightState( const FlashlightState_t &state, const VMatrix &worldToTexture )
{
	m_Flashlight = state;
	m_pFlashlightDepthTexture = nullptr;
	m_FlashlightMatrix = worldToTexture;
}

//-----------------------------------------------------------------------------
// Purpose: Clears every named-shader reference mark ahead of PurgeUnusedVertexAndPixelShaders
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ClearVertexAndPixelShaderRefCounts()
{
	FOR_EACH_HASHTABLE( m_NamedShaderReferences, entry )
	m_NamedShaderReferences[entry] = false;
	++m_nNamedReferenceEpoch;
	// The next use must re-mark cached named bindings before an unused-shader purge.
	m_bNamedVertexShaderDirty |= m_bBoundVertexShaderIsNamed && !m_ActiveSnapshot.vertexShaderName.empty();
	m_bNamedPixelShaderDirty |= m_bBoundPixelShaderIsNamed && !m_ActiveSnapshot.pixelShaderName.empty();
}

//-----------------------------------------------------------------------------
// Purpose: Deletes named combos and files whose (name, static index) is no longer referenced
//-----------------------------------------------------------------------------
void CShaderAPIDX12::PurgeUnusedVertexAndPixelShaders()
{
	++m_nNamedResolveEpoch;
	for ( UtlHashHandle_t it = m_NamedShaderCombos.FirstHandle(); it != m_NamedShaderCombos.InvalidHandle(); )
	{
		const NamedShaderKey &key = m_NamedShaderCombos.Key( it );
		const UtlHashHandle_t reference = m_NamedShaderReferences.Find( NamedShaderKeyView{ key.name.String(), key.staticIndex, -1, key.pixel } );
		const NamedShaderComboDX12 *pinned = m_NamedShaderCombos[it];
		if ( ( pinned && pinned->owner->pinEpoch == m_LevelPinEpoch ) ||
			( reference != m_NamedShaderReferences.InvalidHandle() && m_NamedShaderReferences[reference] ) )
		{
			it = m_NamedShaderCombos.NextHandle( it );
			continue;
		}
		NamedShaderComboDX12 *combo = m_NamedShaderCombos[it];
		ShaderRecordDX12 *record = combo ? combo->Record() : nullptr;
		const bool vertexBound = combo && m_BoundNamedCombos[0] == combo;
		const bool pixelBound = combo && m_BoundNamedCombos[1] == combo;
		if ( combo && --combo->owner->references == 0 )
		{
			NamedShaderRecordDX12 *owner = combo->owner;
			RetireShaderPipelines( record );
			m_NamedShaderRecords.Remove( owner->key );
			delete record;
			delete owner;
		}
		if ( vertexBound ) m_BoundNamedCombos[0] = nullptr;
		if ( pixelBound ) m_BoundNamedCombos[1] = nullptr;
		delete combo;
		it = m_NamedShaderCombos.RemoveAndAdvance( it );
		if ( vertexBound )
			m_bNamedVertexShaderDirty = !m_ActiveSnapshot.vertexShaderName.empty();
		if ( pixelBound )
			m_bNamedPixelShaderDirty = !m_ActiveSnapshot.pixelShaderName.empty();
	}
	for ( UtlHashHandle_t it = m_NamedShaderFiles.FirstHandle(); it != m_NamedShaderFiles.InvalidHandle(); )
	{
		// Sign-on clears material reference marks after level warmup. Infrequent
		// effects must not lose their decoded CPU payloads in that sweep.
		if ( m_LevelShaderFiles.Find( m_NamedShaderFiles[it] ) != m_LevelShaderFiles.InvalidIndex() )
		{
			it = m_NamedShaderFiles.NextHandle( it );
			continue;
		}
		bool referenced = false;
		const char *fileKey = m_NamedShaderFiles.Key( it ).String();
		FOR_EACH_HASHTABLE( m_NamedShaderReferences, entry )
		{
			const NamedShaderKey &key = m_NamedShaderReferences.Key( entry );
			if ( m_NamedShaderReferences[entry] && key.pixel == ( fileKey[0] == 'p' ) && !V_strcmp( fileKey + 2, key.name.String() ) )
			{
				referenced = true;
				break;
			}
		}
		if ( referenced )
			it = m_NamedShaderFiles.NextHandle( it );
		else
		{
			delete m_NamedShaderFiles[it];
			it = m_NamedShaderFiles.RemoveAndAdvance( it );
		}
	}
	for ( UtlHashHandle_t it = m_NamedShaderReferences.FirstHandle(); it != m_NamedShaderReferences.InvalidHandle(); )
		if ( !m_NamedShaderReferences[it] )
			it = m_NamedShaderReferences.RemoveAndAdvance( it );
		else
			it = m_NamedShaderReferences.NextHandle( it );
}

void CShaderAPIDX12::DXSupportLevelChanged()
{
	ClearSnapshots();
}

void CShaderAPIDX12::EnableUserClipTransformOverride( bool bEnable )
{
	m_bUserClipViewOverride = bEnable;
}

void CShaderAPIDX12::UserClipTransform( const VMatrix &worldToView )
{
	m_UserClipView = worldToView;
}

//-----------------------------------------------------------------------------
// Purpose: Union of the morph formats of the given snapshots
//-----------------------------------------------------------------------------
MorphFormat_t CShaderAPIDX12::ComputeMorphFormat( int count, StateSnapshot_t *ids ) const
{
	MorphFormat_t format = 0;
	if ( ids )
		for ( int i = 0; i < count; ++i )
			if ( ids[i] >= 0 && static_cast<size_t>( ids[i] ) < m_Snapshots.Count() )
				format |= m_Snapshots[ids[i]].morph;
	return format;
}

void CShaderAPIDX12::HandleDeviceLost()
{
	if ( m_pDevice && m_pDevice->NativeDevice() )
		Warning( "ShaderAPIDX12: device removal reason 0x%08x\n", static_cast<unsigned>( m_pDevice->NativeDevice()->GetDeviceRemovedReason() ) );
}

void CShaderAPIDX12::EnableLinearColorSpaceFrameBuffer( bool bEnable )
{
	if ( m_bLinearColorSpaceFramebuffer != bEnable )
	{
		FlushBufferedPrimitives();
		m_bLinearColorSpaceFramebuffer = bEnable;
	}
}

void CShaderAPIDX12::SetFullScreenTextureHandle( ShaderAPITextureHandle_t h )
{
}

//-----------------------------------------------------------------------------
// Rendering parameters; DX12 status parameters are read-only
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetIntRenderingParameter( int parm_number, int value )
{
	if ( parm_number == INT_RENDERPARM_DX12_UPSCALE_PROBE )
	{
		m_UpscalerProbeRequested = 1;
		return;
	}
	if ( m_pDevice && m_pDevice->Lighting().ShadowPassActive() &&
		( parm_number == INT_RENDERPARM_DX12_MOTION_PASS || parm_number == INT_RENDERPARM_DX12_MOTION_OBJECT ||
		  parm_number == INT_RENDERPARM_DX12_UPSCALE_MODE || parm_number == INT_RENDERPARM_DX12_UPSCALE_DISPATCH ||
		  parm_number == INT_RENDERPARM_DX12_FRAMEGEN_VIEW || parm_number == INT_RENDERPARM_DX12_FRAMEGEN_DISPATCH ||
		  parm_number == INT_RENDERPARM_DX12_FRAMEGEN_FRAME || parm_number == INT_RENDERPARM_DX12_PBR_GBUFFER_PASS ) )
		return;
	if ( parm_number == INT_RENDERPARM_DX12_MOTION_STATUS || parm_number == INT_RENDERPARM_DX12_UPSCALE_STATUS || parm_number == INT_RENDERPARM_DX12_UPSCALE_CAPS || parm_number == INT_RENDERPARM_DX12_NR_STATUS ||
	     parm_number == INT_RENDERPARM_DX12_MOTION_BLUR_STATIC || parm_number == INT_RENDERPARM_DX12_FRAME_EPOCH )
		return;
	if ( parm_number >= 0 && parm_number < (int)ARRAYSIZE( m_RenderingInts ) )
		m_RenderingInts[parm_number] = value;
	if ( parm_number == INT_RENDERPARM_DX12_MOTION_PASS )
		SetMotionPass( value );
	else if ( parm_number == INT_RENDERPARM_DX12_PBR_GBUFFER_PASS )
		SetGBufferPass( value );
	else if ( parm_number == INT_RENDERPARM_DX12_MOTION_OBJECT )
		m_nMotionObjectKey = value;
	else if ( parm_number == INT_RENDERPARM_DX12_UPSCALE_MODE )
		SetUpscalerMode( value );
	else if ( parm_number == INT_RENDERPARM_DX12_UPSCALE_DISPATCH )
		DispatchUpscaler( value );
	else if ( parm_number == INT_RENDERPARM_DX12_FRAMEGEN_VIEW )
		SetFrameGenView( value );
	else if ( parm_number == INT_RENDERPARM_DX12_FRAMEGEN_DISPATCH )
		DispatchFrameGen( value );
	else if ( parm_number == INT_RENDERPARM_DX12_FRAMEGEN_FRAME )
	{
		m_nFrameGenFrameId = static_cast<uint32_t>( value ) & 0x0FFFFFFFu;
		m_nFrameGenFrameIdFrame = m_nFrameCounter;
	}
}

void CShaderAPIDX12::SetVectorRenderingParameter( int parm_number, Vector const &value )
{
	if ( parm_number >= 0 && parm_number < (int)ARRAYSIZE( m_RenderingVectors ) )
		m_RenderingVectors[parm_number] = value;
}

float CShaderAPIDX12::GetFloatRenderingParameter( int parm_number ) const
{
	if ( parm_number == FLOAT_RENDERPARM_DX12_MOTION_STATIC_BOUND )
		return MotionQuiet() ? m_flMotionQuietBound : 0.f;
	return parm_number >= 0 && parm_number < (int)ARRAYSIZE( m_RenderingFloats ) ? m_RenderingFloats[parm_number] : 0.0f;
}

int CShaderAPIDX12::GetIntRenderingParameter( int parm_number ) const
{
	if ( parm_number == INT_RENDERPARM_DX12_UPSCALE_CAPS )
		return m_UpscalerCapabilities;
	if ( parm_number == INT_RENDERPARM_DX12_MOTION_BLUR_STATIC )
		return MotionQuiet() ? 1 : 0;
	if ( parm_number == INT_RENDERPARM_DX12_FRAME_EPOCH )
		return m_pDevice && m_pDevice->IsRecordingOwner() ? static_cast<int>( m_nFrameCounter & 0x7FFFFFFFull ) : -1;
	return parm_number >= 0 && parm_number < (int)ARRAYSIZE( m_RenderingInts ) ? m_RenderingInts[parm_number] : 0;
}

Vector CShaderAPIDX12::GetVectorRenderingParameter( int parm_number ) const
{
	if ( parm_number == VECTOR_RENDERPARM_DX12_MODEL_LIGHTING_ORIGIN )
		return m_LightingOrigin;
	return parm_number >= 0 && parm_number < (int)ARRAYSIZE( m_RenderingVectors ) ? m_RenderingVectors[parm_number] : Vector( 0, 0, 0 );
}

void CShaderAPIDX12::SetFastClipPlane( const float *pPlane )
{
	if ( pPlane )
		SetFloat4DX12( m_FastClipPlane, pPlane[0], pPlane[1], pPlane[2], -pPlane[3] );
}

void CShaderAPIDX12::EnableFastClip( bool bEnable )
{
	m_bFastClipEnabled = bEnable;
}

void CShaderAPIDX12::GetMaxToRender( IMesh *pMesh, bool bMaxUntilFlush, int *pMaxVerts, int *pMaxIndices )
{
	if ( pMaxVerts )
		*pMaxVerts = 65536;
	if ( pMaxIndices )
		*pMaxIndices = INDEX_BUFFER_SIZE;
}

int CShaderAPIDX12::GetMaxVerticesToRender( IMaterial *pMaterial )
{
	return 65536;
}

int CShaderAPIDX12::GetMaxIndicesToRender()
{
	return INDEX_BUFFER_SIZE;
}

void CShaderAPIDX12::DisableAllLocalLights()
{
	for ( LightDesc_t &light : m_Lights )
		light.m_Type = MATERIAL_LIGHT_DISABLE;
	m_bLightingDirty = true;
}

//-----------------------------------------------------------------------------
// Purpose: Snapshot sort order: non-alpha-tested first, then non-translucent, then by id
//-----------------------------------------------------------------------------
int CShaderAPIDX12::CompareSnapshots( StateSnapshot_t snapshot0, StateSnapshot_t snapshot1 )
{
	if ( snapshot0 == snapshot1 )
		return 0;
	if ( snapshot0 < 0 || snapshot1 < 0 || snapshot0 >= (StateSnapshot_t)m_Snapshots.Count() || snapshot1 >= (StateSnapshot_t)m_Snapshots.Count() )
		return snapshot0 < snapshot1 ? -1 : 1;
	const Snapshot &a = m_Snapshots[snapshot0], &b = m_Snapshots[snapshot1];
	if ( a.alphaTest != b.alphaTest )
		return a.alphaTest ? 1 : -1;
	if ( a.translucent != b.translucent )
		return a.translucent ? 1 : -1;
	return snapshot0 < snapshot1 ? -1 : 1;
}

//-----------------------------------------------------------------------------
// Purpose: Flex mesh in DX9's CMeshMgr::GetFlexMesh layout (28-byte position, wrinkle, normal delta)
//-----------------------------------------------------------------------------
IMesh *CShaderAPIDX12::GetFlexMesh()
{
	if ( !m_pFlexMesh )
		m_pFlexMesh = new CMeshDX12( VERTEX_POSITION | VERTEX_NORMAL | VERTEX_WRINKLE | VERTEX_FORMAT_USE_EXACT_FORMAT, 65536, true, []( void *context, CMeshDX12 *m, int f, int n, const CPrimList *more, int moreCount )
		    {
			    static_cast<CShaderAPIDX12 *>( context )->DrawMaterialMesh( m, f, n, more, moreCount );
		    },
		    this );
	return m_pFlexMesh;
}

void CShaderAPIDX12::SetFlashlightStateEx( const FlashlightState_t &state, const VMatrix &worldToTexture, ITexture *pFlashlightDepthTexture )
{
	m_Flashlight = state;
	m_pFlashlightDepthTexture = pFlashlightDepthTexture;
	m_FlashlightMatrix = worldToTexture;
}

bool CShaderAPIDX12::SupportsMSAAMode( int nMSAAMode )
{
	return m_pDevice && m_pDevice->SupportsMSAA( nMSAAMode );
}

//-----------------------------------------------------------------------------
// Purpose: Releases or reacquires GPU resources for the recording owner
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::OwnGPUResources( bool bEnable )
{
	if ( !m_pDevice || !m_pDevice->IsRecordingOwner() )
		return false;
	if ( bEnable )
		m_pDevice->ReacquireResources();
	else
		m_pDevice->ReleaseResources();
	return m_pDevice->IsUsingGraphics();
}

void CShaderAPIDX12::GetFogDistances( float *fStart, float *fEnd, float *fFogZ )
{
	if ( fStart )
		*fStart = m_flFogStart;
	if ( fEnd )
		*fEnd = m_flFogEnd;
	if ( fFogZ )
		*fFogZ = m_flFogZ;
}

void CShaderAPIDX12::BeginPIXEvent( unsigned long color, const char *szName )
{
	(void)color;
	if ( m_pDevice )
		m_pDevice->BeginGpuPIXEvent( szName );
}

void CShaderAPIDX12::EndPIXEvent()
{
	if ( m_pDevice )
		m_pDevice->EndGpuPIXEvent();
}

void CShaderAPIDX12::SetPIXMarker( unsigned long color, const char *szName )
{
	(void)color;
	if ( m_pDevice )
		m_pDevice->SetGpuPIXMarker( szName );
}

void CShaderAPIDX12::EnableAlphaToCoverage()
{
	m_bAlphaToCoverage = true;
}

void CShaderAPIDX12::DisableAlphaToCoverage()
{
	m_bAlphaToCoverage = false;
}

void CShaderAPIDX12::ComputeVertexDescription( unsigned char *pBuffer, VertexFormat_t vertexFormat, MeshDesc_t &desc ) const
{
	ComputeVertexLayoutDX12( vertexFormat, pBuffer, &desc );
}

bool CShaderAPIDX12::SupportsShadowDepthTextures( void )
{
	return true;
}

void CShaderAPIDX12::SetDisallowAccess( bool bDisallow )
{
	m_bDisallowAccess = bDisallow;
}

void CShaderAPIDX12::EnableShaderShaderMutex( bool bEnable )
{
	m_bMutexEnabled = bEnable;
}

void CShaderAPIDX12::ShaderLock()
{
	if ( m_bMutexEnabled )
		m_ShaderMutex.Lock();
}

void CShaderAPIDX12::ShaderUnlock()
{
	if ( m_bMutexEnabled )
		m_ShaderMutex.Unlock();
}

ImageFormat CShaderAPIDX12::GetShadowDepthTextureFormat( void )
{
	return IMAGE_FORMAT_NV_INTZ;
}

bool CShaderAPIDX12::SupportsFetch4( void )
{
	return false;
}

void CShaderAPIDX12::SetShadowDepthBiasFactors( float fShadowSlopeScaleDepthBias, float fShadowDepthBias )
{
	m_FastFloatParams[0] = fShadowSlopeScaleDepthBias;
	m_FastFloatParams[1] = fShadowDepthBias;
}

//-----------------------------------------------------------------------------
// Explicit vertex/index buffer binding and drawing
//-----------------------------------------------------------------------------
void CShaderAPIDX12::BindVertexBuffer( int stream, IVertexBuffer *buffer, int offset, int firstVertex, int vertexCount, VertexFormat_t format, int repetitions )
{
	if ( stream < 0 || stream >= static_cast<int>( ARRAYSIZE( m_BoundVertexBuffers ) ) )
		return;
	VertexBindingDX12 &binding = m_BoundVertexBuffers[stream];
	binding = {};
	if ( !buffer || offset < 0 || firstVertex < 0 || vertexCount <= 0 || repetitions <= 0 )
		return;
	binding = { static_cast<CVertexBufferDX12 *>( buffer ), static_cast<uint32_t>( offset ), static_cast<uint32_t>( firstVertex ), static_cast<uint32_t>( vertexCount ), static_cast<uint32_t>( repetitions ), format ? format : buffer->GetVertexFormat() };
}

void CShaderAPIDX12::BindIndexBuffer( IIndexBuffer *buffer, int offset )
{
	m_pBoundIndexBuffer = offset >= 0 ? static_cast<CIndexBufferDX12 *>( buffer ) : nullptr;
	m_nBoundIndexOffset = offset >= 0 ? static_cast<size_t>( offset ) : 0;
}

void CShaderAPIDX12::Draw( MaterialPrimitiveType_t primitive, int firstIndex, int indexCount )
{
	DrawBuffers( m_BoundVertexBuffers, m_pBoundIndexBuffer, m_nBoundIndexOffset, primitive, firstIndex, indexCount );
}

void CShaderAPIDX12::PerformFullScreenStencilOperation()
{
	FlushBufferedPrimitives();
	DrawMaskedClear( false, false, false, nullptr, true );
}

void CShaderAPIDX12::SetScissorRect( const int nLeft, const int nTop, const int nRight, const int nBottom, const bool bEnableScissor )
{
	m_FastIntParams[0] = nLeft;
	m_FastIntParams[1] = nTop;
	m_FastIntParams[2] = nRight;
	m_FastIntParams[3] = nBottom;
	m_FastIntParams[4] = bEnableScissor ? 1 : 0;
}

bool CShaderAPIDX12::SupportsCSAAMode( int nNumSamples, int nQualityLevel )
{
	(void)nNumSamples;
	(void)nQualityLevel;
	return false;
}

void CShaderAPIDX12::InvalidateDelayedShaderConstants()
{
	m_nPixelFogRegister = -1;
}

float CShaderAPIDX12::GammaToLinear_HardwareSpecific( float gamma ) const
{
	return gamma <= 0.04045f ? gamma / 12.92f : powf( ( gamma + 0.055f ) / 1.055f, 2.4f );
}

float CShaderAPIDX12::LinearToGamma_HardwareSpecific( float linear ) const
{
	return linear <= 0.0031308f ? linear * 12.92f : 1.055f * powf( linear, 1.f / 2.4f ) - 0.055f;
}

void CShaderAPIDX12::SetLinearToGammaConversionTextures( ShaderAPITextureHandle_t hSRGBWriteEnabledTexture, ShaderAPITextureHandle_t hIdentityTexture )
{
}

ImageFormat CShaderAPIDX12::GetNullTextureFormat( void )
{
	return IMAGE_FORMAT_RGBA8888;
}

void CShaderAPIDX12::BindVertexTexture( VertexTextureSampler_t nSampler, ShaderAPITextureHandle_t textureHandle )
{
	if ( nSampler >= 0 && nSampler < (int)ARRAYSIZE( m_VertexTextures ) )
		m_VertexTextures[nSampler] = textureHandle;
}

void CShaderAPIDX12::EnableHWMorphing( bool bEnable )
{
	m_bMorphing = bEnable;
}

void CShaderAPIDX12::SetFlexWeights( int nFirstWeight, int nCount, const MorphWeight_t *pWeights )
{
	(void)nFirstWeight;
	(void)nCount;
	(void)pWeights;
}

//-----------------------------------------------------------------------------
// Purpose: Clamped maximum fog density
//-----------------------------------------------------------------------------
void CShaderAPIDX12::FogMaxDensity( float density )
{
	density = clamp( density, 0.f, 1.f );
	if ( m_flFogMaxDensity != density )
	{
		m_flFogMaxDensity = density;
		m_bFogDirty = true;
	}
}

void CShaderAPIDX12::CreateTextures( ShaderAPITextureHandle_t *pHandles, int count, int width, int height, int depth, ImageFormat dstImageFormat, int numMipLevels, int numCopies, int flags, const char *pDebugName, const char *pTextureGroupName )
{
	if ( !pHandles )
		return;
	for ( int i = 0; i < count; ++i )
		pHandles[i] = CreateTexture( width, height, depth, dstImageFormat, numMipLevels, numCopies, flags, pDebugName, pTextureGroupName );
}

void CShaderAPIDX12::AcquireThreadOwnership()
{
	if ( m_pDevice && !m_pDevice->AcquireRecordingOwnership() )
		Warning( "ShaderAPIDX12: AcquireThreadOwnership failed\n" );
}

void CShaderAPIDX12::ReleaseThreadOwnership()
{
	if ( m_pDevice )
		m_pDevice->ReleaseRecordingOwnership();
}

void CShaderAPIDX12::EnableBuffer2FramesAhead( bool bEnable )
{
	(void)bEnable;
}

void CShaderAPIDX12::PrintfVA( char *fmt, va_list vargs )
{
	if ( fmt )
		vprintf( fmt, vargs );
}

//-----------------------------------------------------------------------------
// Purpose: printf to stdout
//-----------------------------------------------------------------------------
void CShaderAPIDX12::Printf( const char *fmt, ... )
{
	if ( fmt )
	{
		va_list args;
		va_start( args, fmt );
		vprintf( fmt, args );
		va_end( args );
	}
}

float CShaderAPIDX12::Knob( char *name, float *value )
{
	if ( !name )
		return 0.f;
	if ( value )
	{
		m_Knobs[m_Knobs.Insert( name, *value )] = *value;
		return *value;
	}
	const UtlHashHandle_t found = m_Knobs.Find( name );
	return found == m_Knobs.InvalidHandle() ? 0.f : m_Knobs[found];
}

void CShaderAPIDX12::OverrideAlphaWriteEnable( bool bEnable, bool bAlphaWriteEnable )
{
	m_bAlphaWriteOverride = bEnable;
	m_bAlphaWriteOverrideValue = bAlphaWriteEnable;
}

void CShaderAPIDX12::OverrideColorWriteEnable( bool bOverrideEnable, bool bColorWriteEnable )
{
	m_bColorWriteOverride = bOverrideEnable;
	m_bColorWriteOverrideValue = bColorWriteEnable;
}

int CShaderAPIDX12::VertexFormatSize( VertexFormat_t vertexFormat ) const
{
	return VertexFormatSizeDX12( vertexFormat );
}

void CShaderAPIDX12::SceneFogRadial( bool bRadial )
{
	m_bFogRadial = bRadial;
}

bool CShaderAPIDX12::GetSceneFogRadial()
{
	return m_bFogRadial;
}

//-----------------------------------------------------------------------------
// Purpose: HDR display output (IShaderAPIDX12); plain stores read at Present
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetHdrOutput( bool bEnable, float flUiNits )
{
	const float flClamped = flUiNits > 0.f && flUiNits < 100000.f ? flUiNits : 1.f;
	int nBits;
	memcpy( &nBits, &flClamped, sizeof( nBits ) );
	m_nHdrOutputUiNitsBits = nBits;
	m_nHdrOutputEnabled = bEnable ? 1 : 0;
}

int CShaderAPIDX12::HdrDisplayStatus()
{
	return m_pDevice ? m_pDevice->HdrDisplayStatus() : 0;
}

bool CShaderAPIDX12::HdrOutputCapable()
{
	return m_pDevice && m_pDevice->PresentFormatIsFp16();
}


void CShaderAPIDX12::SetGpuTimingEnabled( bool bEnabled )
{
	m_nGpuTimingEnabled = bEnabled ? 1 : 0;
	if ( !bEnabled )
	{
		AUTO_LOCK( m_GpuTimingMutex );
		m_GpuTimingSnapshot = {};
	}
}

bool CShaderAPIDX12::GetGpuTiming( ShaderAPIDX12GpuTiming_t &timing )
{
	AUTO_LOCK( m_GpuTimingMutex );
	timing = m_GpuTimingSnapshot;
	return timing.available;
}

int CShaderAPIDX12::AdapterPerformanceTier()
{
	return m_pDevice ? m_pDevice->PerformanceTier() : SHADERAPIDX12_ADAPTER_TIER_UNKNOWN;
}

bool CShaderAPIDX12::GetVideoMemory( uint64 &nUsage, uint64 &nBudget, uint64 &nDedicated )
{
	uint64_t usage = 0, budget = 0;
	if ( !m_pDevice || !m_pDevice->QueryLocalVideoMemory( usage, budget ) )
		return false;
	nUsage = usage;
	nBudget = budget;
	nDedicated = g_pHardwareConfigDX12 ? g_pHardwareConfigDX12->DedicatedVideoMemory() : 0;
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Present-time scale of the FP16 scRGB swap chain: UI nits / 80 while HDR output is on
//-----------------------------------------------------------------------------
float CShaderAPIDX12::PresentOutputScale() const
{
	int nBits = m_nHdrOutputUiNitsBits;
	float flUiNits = 1.f;
	memcpy( &flUiNits, &nBits, sizeof( flUiNits ) );
	return m_nHdrOutputEnabled && m_pDevice && m_pDevice->PresentFormatIsFp16() ? MAX( flUiNits, 1.f ) / 80.f : 1.f;
}

int CShaderAPIDX12::SceneSampleCount()
{
	return m_pDevice ? m_pDevice->SceneSampleCount() : 1;
}
} // namespace shaderapidx12
