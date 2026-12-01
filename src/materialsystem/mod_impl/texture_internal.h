// Share texture descriptors and owner-only storage across texture, target and LUT code.
#pragma once

#include "mod_core.h"
#include "texture_layout.h"
#include "tier1/utlstring.h"
#include "tier1/utlvector.h"

namespace materialsystem_mod
{
struct TextureAccess
{
	using State = CTexture::State;

	static State &Data( ITexture &texture ) { return *static_cast<CTexture &>( texture ).m_State; }

	static const State &Data( const ITexture &texture ) { return *static_cast<const CTexture &>( texture ).m_State; }
};

struct MaterialTransaction
{
	MaterialTransaction() { BeginMaterialTransaction(); }

	~MaterialTransaction() { EndMaterialTransaction(); }

	MaterialTransaction( const MaterialTransaction & ) = delete;
	MaterialTransaction &operator=( const MaterialTransaction & ) = delete;
};

struct TextureResource
{
	uint32 type;
	int offset, size;
};

struct TargetRequest
{
	int width = 0, height = 0;
	RenderTargetSizeMode_t size = RT_SIZE_DEFAULT;
	ImageFormat format = IMAGE_FORMAT_UNKNOWN;
	MaterialRenderTargetDepth_t depth = MATERIAL_RT_DEPTH_SHARED;
	uint32 textureFlags = 0, targetFlags = 0;
	uint32 gpuFlags = 0;
	bool explicitRT = false;
};

enum SceneAttachment : uint8
{
	SceneColor, SceneDepth, SceneStencil, SceneContactDepth, SceneNormal, SceneSpecular, SceneAlbedo,
	SceneEnvironment, SceneResponse, SceneDirectSpecular, SceneSpecularDistance, SceneAttachmentCount
};

struct CTexture::State
{
	// Registry and descriptors are mutated only on main at quiescence, with the immediate owner acquired.
	// Handles can be read on replay; packet references are atomic. Streaming demand is a one-way owner signal.
	enum class Source : uint8
	{
		File,
		Procedural,
		Bits,
		Target,
		Lightmap
	};
	CUtlString m_Name, m_Group;
	CInterlockedInt m_Refs{ 0 };
	CInterlockedInt m_WantsFine{ 0 };
	Source m_Source = Source::File;
	TextureExtent m_Mapping, m_Actual;
	ImageFormat m_Format = IMAGE_FORMAT_RGBA8888, m_SourceFormat = IMAGE_FORMAT_RGBA8888;
	int m_Frames = 1, m_Mips = 1, m_AuthoredMips = 1, m_AuthoredFaces = 1;
	int m_MipBias = 0, m_LODOverride = 0, m_DimensionLimit = -1;
	uint32 m_Flags = 0, m_CreationFlags = 0;
	uint64 m_Revision = 0;
	bool m_Complain = true, m_LoadFailed = false, m_ForcedError = false, m_Warned = false;
	bool m_Standard = false, m_DepthOnly = false;
	Vector m_Reflectivity{ 0.5f, 0.5f, 0.5f };
	CUtlVector<ShaderAPITextureHandle_t> m_Handles;
	ShaderAPITextureHandle_t m_DepthHandle = SHADER_RENDERTARGET_NONE;
	TargetRequest m_Target;
	SceneAttachment m_SceneAttachment = SceneAttachmentCount;
	ITextureRegenerator *m_Regenerator = nullptr;
	CUtlVector<byte> m_SourceBits;
	int m_LowWidth = 0, m_LowHeight = 0;
	CUtlVector<byte> m_LowRGB, m_ResourceBytes;
	CUtlVector<TextureResource> m_Resources;
	int m_LightmapPage = -1;
};

using TextureState = TextureAccess::State;

void NormalizeTextureName( const char *name, char *normalized, int capacity );
void TextureFilename( const CTexture &texture, char *filename, int capacity );
CTexture *FindTextureObject( const char *name );
CTexture &NewTextureObject( const char *name, const char *group, const char *unnamedPrefix );
CUtlVector<CTexture *> &TextureObjects();
CTexture &MakeProceduralTexture( const char *name, const char *group, TextureExtent size, ImageFormat format,
    uint32 flags );
void RetireTexture( CTexture &texture );
void ReleaseTextureStorage( TextureState &state );
void WarnTexture( TextureState &state, const char *message );
uint32 TextureAlphaFlags( ImageFormat format );

shaderapidx12::IMatSysBackendDX12 &TextureBackend();
void ReadNativeTextureExtent( TextureState &state );
void SetTextureSampler( const TextureState &state, ShaderAPITextureHandle_t handle );
bool DownloadTextureNow( CTexture &texture, Rect_t *rect, uint32 flags );
bool QueueProceduralSubrect( CTexture &texture, const Rect_t &rect );
bool UploadFileTexture( CTexture &texture, const CVtfReader &reader, uint32 flags );
bool AllocateTargetStorage( CTexture &texture, bool allocate = true );
void ResolveTemporaryTarget( ITexture &texture );
void ShutdownTextureUpload();

void CacheStandardRenderTargets();
void ForgetStandardRenderTargets();
ITexture *StandardRenderTarget( StandardTextureId_t id );
ITexture *ActiveColorCorrectionTexture( int slot );
void ReplayColorCorrectionUpload( ColorCorrectionHandle_t handle, const void *colors );
} // namespace materialsystem_mod
