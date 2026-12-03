// Optional DX12 dynamic shader primitives. The stock IShaderDynamicAPI ABI is unchanged.
#pragma once

#include "shaderapi/ishaderdynamic.h"
#include "shaderapi/shaderpass_dx12.h"
#include "tier1/interface.h"

#define SHADERDYNAMICDX12_INTERFACE_VERSION "ShaderDynamicDX12_002"

class IShaderDynamicDX12
{
public:
	virtual void SetComputeShaderIndex( int dynamicIndex ) = 0;
	// Bind the values of material texture vars, or bind a texture by its scene name. Null unbinds a slot.
	virtual void BindComputeTexture( uint32 slot, bool uav, ITexture *texture, const TextureViewDX12 &view = {} ) = 0;
	virtual void BindComputeBuffer( uint32 slot, bool uav, const ComputeBufferView &view ) = 0;
	virtual void BindComputeSceneTexture( uint32 slot, CUtlStringToken name, const TextureViewDX12 &view = {} ) = 0;
	virtual void BindComputeSceneBuffer( uint32 slot, CUtlStringToken name ) = 0;
	// b0, space1. Bytes are copied by the call; assemble them from the current material vars.
	virtual void SetComputeShaderConstants( const void *data, uint32 size ) = 0;

	// Graphics SRVs address native t-registers. Keep using the stock texture API for ordinary sampler bindings.
	virtual void BindPixelTexture( uint32 slot, uint32 space, ITexture *texture, const TextureViewDX12 &view = {} ) = 0;
	virtual void BindPixelSceneTexture( uint32 slot, uint32 space, CUtlStringToken name,
		const TextureViewDX12 &view = {} ) = 0;
	virtual void BindPixelSceneBuffer( uint32 slot, uint32 space, CUtlStringToken name ) = 0;
	virtual RenderPassStateDX12 GetPassState() const = 0;
	virtual bool HasSceneTexture( CUtlStringToken name ) const = 0;
};

inline IShaderDynamicDX12 *GetShaderDynamicDX12( IShaderDynamicAPI *pShaderAPI )
{
	struct InterfacePair
	{
		IShaderDynamicAPI *stock = nullptr;
		IShaderDynamicDX12 *native = nullptr;
	};
	// DX12 stdshaders and their backend share the same connection lifetime.
	static const InterfacePair interfaces = [] {
		const auto factory = Sys_GetFactory( "shaderapidx12" );
		return factory ? InterfacePair{
			static_cast<IShaderDynamicAPI *>( factory( SHADERDYNAMIC_INTERFACE_VERSION, nullptr ) ),
			static_cast<IShaderDynamicDX12 *>( factory( SHADERDYNAMICDX12_INTERFACE_VERSION, nullptr ) ) } :
			InterfacePair{};
	}();
	return pShaderAPI == interfaces.stock ? interfaces.native : nullptr;
}
