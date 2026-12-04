//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: DXBC/DXIL shader reflection (see shader_reflect_dx12.h).
//
//=============================================================================//
#include "shader_reflect_dx12.h"
#include <windows.h>
#include <d3dcompiler.h>
#include <dxcapi.h>
#include <wrl/client.h>
#include <cstring>
#include <mutex>

namespace shaderapidx12
{

namespace
{

bool ReadU32( const uint8_t *pBytes, size_t nBytes, size_t nOffset, uint32_t &value )
{
	if ( nOffset > nBytes || nBytes - nOffset < sizeof( uint32_t ) )
		return false;
	memcpy( &value, pBytes + nOffset, sizeof( value ) );
	return true;
}

// dxcompiler.dll is loaded once from the directory of this module (game bin, or the ShaderCompiler3 exe directory).
struct DxcLibrary
{
	HMODULE module = nullptr;
	Microsoft::WRL::ComPtr<IDxcUtils> utils;
};

DxcLibrary &Dxc()
{
	static DxcLibrary s_Library;
	static std::once_flag s_Once;
	std::call_once( s_Once, []
	    {
		    HMODULE self = nullptr;
		    wchar_t path[MAX_PATH] = {};
		    if ( !GetModuleHandleExW( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		             reinterpret_cast<LPCWSTR>( &ReflectShaderDX12 ), &self ) ||
		        !GetModuleFileNameW( self, path, MAX_PATH ) )
			    return;
		    wchar_t *slash = wcsrchr( path, L'\\' );
		    if ( !slash || size_t( slash - path ) + 16 >= MAX_PATH )
			    return;
		    wcscpy( slash + 1, L"dxcompiler.dll" );
		    s_Library.module = LoadLibraryExW( path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH );
		    if ( !s_Library.module )
			    return;
		    auto create = reinterpret_cast<DxcCreateInstanceProc>( GetProcAddress( s_Library.module, "DxcCreateInstance" ) );
		    if ( create )
			    create( CLSID_DxcUtils, IID_PPV_ARGS( &s_Library.utils ) );
	    } );
	return s_Library;
}

} // namespace

ShaderBytecodeKindDX12 ClassifyShaderBytecodeDX12( const void *pData, size_t nBytes, uint32_t *pProgramKind )
{
	const uint8_t *pBytes = static_cast<const uint8_t *>( pData );
	uint32_t nTotal = 0, nParts = 0;
	if ( !pBytes || nBytes < 32 || memcmp( pBytes, "DXBC", 4 ) || !ReadU32( pBytes, nBytes, 24, nTotal ) ||
	    nTotal != nBytes || !ReadU32( pBytes, nBytes, 28, nParts ) || !nParts || nParts > ( nBytes - 32 ) / 4 )
		return ShaderBytecodeKindDX12::Invalid;
	ShaderBytecodeKindDX12 kind = ShaderBytecodeKindDX12::Invalid;
	uint32_t nProgramKind = 0;
	for ( uint32_t part = 0; part < nParts; ++part )
	{
		uint32_t nOffset = 0, nLength = 0;
		if ( !ReadU32( pBytes, nBytes, 32 + part * 4, nOffset ) || ( nOffset & 3 ) ||
		    !ReadU32( pBytes, nBytes, size_t( nOffset ) + 4, nLength ) || nLength > nBytes - nOffset - 8 )
			return ShaderBytecodeKindDX12::Invalid;
		const bool dxbc = !memcmp( pBytes + nOffset, "SHDR", 4 ) || !memcmp( pBytes + nOffset, "SHEX", 4 );
		const bool dxil = !memcmp( pBytes + nOffset, "DXIL", 4 );
		if ( !dxbc && !dxil )
			continue;
		// Both program headers start with the SM4-style version token: kind in bits 16-31, major in bits 4-7.
		uint32_t nVersion = 0;
		if ( kind != ShaderBytecodeKindDX12::Invalid || nLength < 8 || !ReadU32( pBytes, nBytes, size_t( nOffset ) + 8, nVersion ) )
			return ShaderBytecodeKindDX12::Invalid;
		const uint32_t nMajor = ( nVersion >> 4 ) & 0xfu;
		if ( dxbc ? nMajor != 5 : nMajor != 6 )
			return ShaderBytecodeKindDX12::Invalid;
		kind = dxbc ? ShaderBytecodeKindDX12::Dxbc : ShaderBytecodeKindDX12::Dxil;
		nProgramKind = nVersion >> 16;
	}
	if ( pProgramKind )
		*pProgramKind = nProgramKind;
	return kind;
}

bool DxilReflectionAvailableDX12()
{
	return Dxc().utils != nullptr;
}

// Record creation reflects the same bytecode several times in a row (lighting ABI check, early-depth probe, input
// signature, native cbuffers), and a DXIL CreateReflection costs ~0.1 ms: ~1 s of a level's shader warm-up. Each
// thread reuses its few most recent reflections, keyed by the container's content digest and size. Containers
// without a digest are always reflected.
HRESULT ReflectShaderDX12( const void *pBytes, size_t nBytes, ID3D12ShaderReflection **ppReflection )
{
	if ( !ppReflection )
		return E_POINTER;
	*ppReflection = nullptr;
	const ShaderBytecodeKindDX12 kind = ClassifyShaderBytecodeDX12( pBytes, nBytes );
	if ( kind == ShaderBytecodeKindDX12::Invalid )
		return E_INVALIDARG;

	struct Recent
	{
		uint8_t digest[16];
		size_t bytes;
		Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
	};

	thread_local Recent t_Recent[4];
	thread_local unsigned t_Next;
	static const uint8_t kNoDigest[16] = {};
	const uint8_t *digest = static_cast<const uint8_t *>( pBytes ) + 4;
	const bool keyed = memcmp( digest, kNoDigest, sizeof( kNoDigest ) ) != 0;
	if ( keyed )
		for ( const Recent &recent : t_Recent )
			if ( recent.reflection && recent.bytes == nBytes && !memcmp( recent.digest, digest, sizeof( recent.digest ) ) )
				return recent.reflection.CopyTo( ppReflection );
	HRESULT hr;
	if ( kind == ShaderBytecodeKindDX12::Dxbc )
		hr = D3DReflect( pBytes, nBytes, IID_PPV_ARGS( ppReflection ) );
	else
	{
		IDxcUtils *utils = Dxc().utils.Get();
		if ( !utils )
			return HRESULT_FROM_WIN32( ERROR_MOD_NOT_FOUND );
		const DxcBuffer buffer = { pBytes, nBytes, 0 };
		hr = utils->CreateReflection( &buffer, IID_PPV_ARGS( ppReflection ) );
	}
	if ( SUCCEEDED( hr ) && keyed )
	{
		Recent &slot = t_Recent[t_Next++ % ARRAYSIZE( t_Recent )];
		memcpy( slot.digest, digest, sizeof( slot.digest ) );
		slot.bytes = nBytes;
		slot.reflection = *ppReflection;
	}
	return hr;
}

bool ReflectExtraStageDX12( ID3D12ShaderReflection &reflection, const D3D12_SHADER_DESC &desc,
    ExtraStageReflectionDX12 &stage )
{
	if ( D3D12_SHVER_GET_TYPE( desc.Version ) == D3D12_SHVER_HULL_SHADER )
	{
		// cControlPoints is the hull shader's OUTPUT count, not the IA patch size.
		if ( desc.InputPrimitive < D3D_PRIMITIVE_1_CONTROL_POINT_PATCH ||
		    desc.InputPrimitive > D3D_PRIMITIVE_32_CONTROL_POINT_PATCH )
			return false;
		stage.inputControlPoints = desc.InputPrimitive - D3D_PRIMITIVE_1_CONTROL_POINT_PATCH + 1u;
	}
	for ( UINT i = 0; i < desc.BoundResources; ++i )
	{
		D3D12_SHADER_INPUT_BIND_DESC binding{};
		D3D12_SHADER_BUFFER_DESC buffer{};
		if ( FAILED( reflection.GetResourceBindingDesc( i, &binding ) ) ||
		    binding.Type != D3D_SIT_CBUFFER || binding.Space != 0 || binding.BindPoint != 0 ||
		    binding.BindCount != 1 ||
		    FAILED( reflection.GetConstantBufferByName( binding.Name )->GetDesc( &buffer ) ) ||
		    buffer.Size > kExtraStageMaxFloatRegistersDX12 * 16 )
			return false;
		stage.floatRegisters = ( buffer.Size + 15 ) / 16;
	}
	return true;
}
} // namespace shaderapidx12
