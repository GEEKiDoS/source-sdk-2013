// Internal ownership and entry points shared by material-system packages. No stock objects cross this boundary.
#pragma once

#include "mod_abi.h"
#include "mod_dx12_host.h"
#include "../materialsystem_global.h"

namespace materialsystem_mod
{
// System owns the factory, device/module lifetime and config. Interface pointers are borrowed;
// stateful operations require the immediate owner (or an outer material transaction).
void *CreateOwnedInterface( const char *name, int *result );
void *HostFactory( const char *name, int *result );
IShaderDynamicAPI &DynamicAPI();
IMaterialSystemHardwareConfig &HardwareCaps();
CMaterialSystem &MaterialSystem();
void ReleaseShaderObjects();
void RestoreShaderObjects( CreateInterfaceFn factory, int changeFlags );
void HandleShaderThreadEvent( uint32 event );
void BeginMaterialTransaction();
void EndMaterialTransaction();
void ReplayBeginFrame( float frameTime );
void ReplayEndFrame();
void ReplayPresent();

// Materials (2). Producer owns dictionary/proxies; replay uses a separate immutable-until-delta var bank.
// Drain before retiring materials, replacing passes or invalidating pointers to the banks.
bool InitMaterials();
void ShutdownMaterials();
void RecomputeMaterialSnapshots();
IMaterial &ErrorMaterial();
IMaterial *BindMaterial( IMaterial *material, void *proxyData ); // Resolves a replacement and runs proxies now.
IMaterialVar **ReplayMaterialParams( IMaterial &material );
IMaterial *BackingMaterial( IMaterial *material ); // Unwrap subrects; null stays null.
struct MaterialPasses;
MaterialPasses &ReplayMaterialPasses( IMaterial &material );
void RetainMaterial( IMaterial *material );
void ReleaseMaterial( IMaterial *material );

// Shader system (3). Main owns module/dictionary changes after drain. Only the immediate owner draws.
IShaderSystem &ShaderSystemInterface();
bool InitShaders( CreateInterfaceFn factory );
void ShutdownShaders();
bool LoadModShaders( CreateInterfaceFn factory );
void UnloadModShaders();
IShader *FindShader( const char *name );
void DrawMaterialPasses( IMaterial &material, VertexCompressionType_t compression );

// Textures and color correction (4). Identity/descriptors live in the producer's registry; the immediate
// owner performs uploads and maintains the resident handles. Bindings are resolved on replay.
struct StandardTextureView
{
	ShaderAPITextureHandle_t handle;
	int width, height;
};
bool InitTextures();
void ShutdownTextures();
void ReleaseTextureResources();
void ReleaseStandardTextures();
void RestoreRenderTargets();
void RestoreStandardTextures();
void RestoreNonRenderTargetTextures();
void ResetTextureFiltering();
void ResetTempRenderTargets();
ShaderAPITextureHandle_t TextureHandle( ITexture *texture, int frame = 0, int channel = 0 );
StandardTextureView ResolveStandardTexture( StandardTextureId_t id );
void RetainTexture( ITexture *texture );
void ReleaseTexture( ITexture *texture );
IColorCorrectionSystem &ColorCorrectionInterface();

// Lightmaps (5). Producer allocates sort IDs and publishes the page table after updates drain.
// Handle changes require an immediate owner/transaction, not a repack of engine UVs.
void ShutdownLightmaps();
void ReleaseLightmapPages();
void RestoreLightmapPages();
void SetLightmapFiltering( bool enabled );
LightmapAtlasView BorrowLightmapAtlas();
StandardTextureView ResolveLightmapTexture( StandardTextureId_t id, int page );

// Context and geometry (6). Context state belongs to its current recording owner; shader-util direct
// queries always use the immediate state. Current-context pointers are borrowed; creating one adds a ref.
bool InitContexts();
void ShutdownContexts();
IMatRenderContext *ImmediateContext();
IMatRenderContext *ThreadContext();
IMatRenderContext *CreateContext( MaterialContextType_t type );
IMatRenderContext *SetThreadContext( IMatRenderContext *context );
void ReleaseContextResources();
void RestoreContextResources();
void ResetImmediateState();
void SetImmediateFrameTime( float frameTime );
void SyncImmediateMatrices();
void SyncImmediateMatrix( MaterialMatrixMode_t mode );
int ImmediateLightmapPage();
MorphFormat_t ImmediateMorphFormat();
ITexture *ImmediateRenderTarget( int index );
void DrawImmediateClearQuad( unsigned char r, unsigned char g, unsigned char b, unsigned char a,
	bool clearColor, bool clearAlpha, bool clearDepth );
} // namespace materialsystem_mod
