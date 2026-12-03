// Optional shadow-state extension for native DX12 shader stages; the stock IShaderShadow ABI is unchanged.
#pragma once

#include "shaderapi/ishadershadow.h"
#include "shaderapi/shaderpass_dx12.h"
#include "tier1/interface.h"

#define SHADERSHADOWDX12_INTERFACE_VERSION "ShaderShadowDX12_003"

class IShaderShadowDX12
{
public:
	// These stages use dynamic combo zero. A null name unsets the stage.
	// b0, space0 reads the VS float constant bank (SetVertexShaderConstant).
	virtual void SetGeometryShader( const char *pName, int nStaticIndex = 0 ) = 0;
	// Set HS and DS together. Submit consecutive control points per patch, not a strip.
	virtual void SetHullShader( const char *pName, int nStaticIndex = 0 ) = 0;
	virtual void SetDomainShader( const char *pName, int nStaticIndex = 0 ) = 0;
	// A compute snapshot is exclusive of graphics stages. Its bytecode is loaded from the shader pack.
	virtual void SetComputeShader( const char *pName, int nStaticIndex = 0 ) = 0;
	// Native stencil state can address renderer-owned bits; ordinary draws keep the stock stencil API.
	virtual void SetStencilState( const StencilStateDX12 &state ) = 0;
	// RGB uses the supplied source factor and the pixel shader's second color as the destination factor.
	virtual void BlendSecondSourceColor( ShaderBlendFactor_t source ) = 0;
};

inline IShaderShadowDX12 *GetShaderShadowDX12( IShaderShadow *pShadow )
{
	CreateInterfaceFn factory = Sys_GetFactory( "shaderapidx12" );
	if ( !factory || !pShadow || factory( SHADERSHADOW_INTERFACE_VERSION, nullptr ) != pShadow )
		return nullptr;
	return static_cast<IShaderShadowDX12 *>( factory( SHADERSHADOWDX12_INTERFACE_VERSION, nullptr ) );
}
