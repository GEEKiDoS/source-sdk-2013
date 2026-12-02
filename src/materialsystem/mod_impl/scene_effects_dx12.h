// Recording-owner storage for the legacy volumetric render targets.
#pragma once

#include "texture_internal.h"
#include "../shaderapidx12/matsys_backend_dx12.h"

namespace materialsystem_mod
{
class CSceneEffectTarget
{
public:
	bool Resize( int width, int height, ImageFormat format, uint32 flags, const char *name );
	void Release() { ReleaseTextureStorage( TextureAccess::Data( m_Texture ) ); }
	ShaderAPITextureHandle_t Handle() const
	{
		const auto &handles = TextureAccess::Data( m_Texture ).m_Handles;
		return handles.IsEmpty() ? INVALID_SHADERAPI_TEXTURE_HANDLE : handles[0];
	}
	int Mips() const { return TextureAccess::Data( m_Texture ).m_Mips; }
	ITexture *Texture() { return &m_Texture; }

private:
	CTexture m_Texture;
};

class CSceneVolumetrics
{
public:
	void Begin( const DX12VolumetricSettings &settings );
	void Draw();
	void Release();

private:
	CSceneEffectTarget m_Scatter, m_Depth, m_History[2];
	DX12VolumetricSettings m_Settings{};
	DX12ScreenSpaceViewConstants m_HistoryCamera{};
	uint64 m_HistoryFrame = ~0ull;
	int m_HistoryIndex = 0;
};

struct SceneEffectsDX12
{
	CSceneVolumetrics volume;
};
} // namespace materialsystem_mod
