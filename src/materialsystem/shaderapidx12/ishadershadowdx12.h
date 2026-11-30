// Optional shadow-state extension for native DX12 graphics stages; the stock IShaderShadow ABI is unchanged.
#pragma once

#include "shaderapi/ishadershadow.h"
#include "tier1/interface.h"

#define SHADERSHADOWDX12_INTERFACE_VERSION "ShaderShadowDX12_001"

class IShaderShadowDX12
{
public:
	// These stages use dynamic combo zero. A null name unsets the stage.
	// b0, space0 reads the VS float constant bank (SetVertexShaderConstant).
	virtual void SetGeometryShader( const char *pName, int nStaticIndex = 0 ) = 0;
	// Set HS and DS together. Submit consecutive control points per patch, not a strip.
	virtual void SetHullShader( const char *pName, int nStaticIndex = 0 ) = 0;
	virtual void SetDomainShader( const char *pName, int nStaticIndex = 0 ) = 0;
};

inline IShaderShadowDX12 *GetShaderShadowDX12( IShaderShadow *pShadow )
{
	CreateInterfaceFn factory = Sys_GetFactory( "shaderapidx12" );
	if ( !factory || !pShadow || factory( SHADERSHADOW_INTERFACE_VERSION, nullptr ) != pShadow )
		return nullptr;
	return static_cast<IShaderShadowDX12 *>( factory( SHADERSHADOWDX12_INTERFACE_VERSION, nullptr ) );
}
