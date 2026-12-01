// Internal ownership and entry points shared by material-system packages. No stock objects cross this boundary.
#pragma once

#include "mod_abi.h"
#include "mod_dx12_host.h"
#include "../materialsystem_global.h"
#include "tier1/utlvector.h"

class CBasePerMaterialContextData;

namespace shaderapidx12
{
class IMatSysBackendDX12;
}

namespace materialsystem_mod
{
namespace packet
{
struct MaterialVarDelta;
}

// System owns the factory, device/module lifetime and config. Interface pointers are borrowed;
// stateful operations require the immediate owner (or an outer material transaction).
bool OwnedBringUpRequested();
void *CreateOwnedInterface( const char *name, int *result );
void *HostFactory( const char *name, int *result );
CreateInterfaceFn ModuleFactory( CSysModule *module ); // The shim owns CreateInterface; don't link tier1's factory.
IShaderDynamicAPI &DynamicAPI();
IMaterialSystemHardwareConfig &HardwareCaps();
shaderapidx12::IMatSysBackendDX12 &TextureBackend();
bool NativeComputeEnabled();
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
void ReloadMaterialFiles( IFileList &files );
void AssignMaterialEnumerationIDs();
bool MaterialHasReferences( IMaterial &material );
void ReplayMaterialVarDelta( const packet::MaterialVarDelta &delta );
void SetMaterialReplayActive( bool active );
void SetMaterialVarLocalCubemap( IMaterialVar &var );
void SetMaterialShaderDefault( IShader &shader, int index, IMaterialVar &var );
int MaterialFlagCount();
const char *MaterialFlagName( int index );
IMaterial &ErrorMaterial();
IMaterial *BindMaterial( IMaterial *material, void *proxyData ); // Resolves a replacement and runs proxies now.
IMaterialVar **ReplayMaterialParams( IMaterial &material );
IMaterial *BackingMaterial( IMaterial *material ); // Unwrap subrects; null stays null.
// Shader system fills these at snapshot time; material owns their lifetime and increments varChangeID
// on replay writes. Drain before invalidation; destroy contexts before unloading their shader DLL.
struct MaterialSnapshotSet
{
	CUtlVector<StateSnapshot_t> snapshots;
	CUtlVector<CBasePerMaterialContextData *> contexts;
};

struct MaterialPasses
{
	IShader *shader = nullptr;
	CUtlVector<MaterialSnapshotSet> variants; // Indexed by shader modulation flags; opaque is slot zero.
	VertexFormat_t vertexFormat = 0, vertexUsage = 0;
	MorphFormat_t morphFormat = 0;
	uint32 varChangeID = 0;
	bool translucent = false, alphaTested = false;
};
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
void InitMaterialShaderParams( IShader &shader, IMaterialVar **params, const char *materialName );
void InitMaterialShaderInstance( IShader &shader, IMaterialVar **params, const char *materialName,
	const char *textureGroup );
bool BuildMaterialSnapshots( IMaterial &material, IShader &shader );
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
void CollectUnusedTextures();
void ReleaseTextureResources();
void ReleaseStandardTextures();
void AllocateFullScreenTexture();
void RestoreRenderTargets();
void RestoreStandardTextures();
void RestoreNonRenderTargetTextures();
void ResetTextureFiltering();
void ReloadTextureFiles( IFileList &files );
// Main calls this before frame hand-off; poll completions without a lock and transact only for pending uploads.
void UpdateTextureStreaming();
void ResetTempRenderTargets();
ShaderAPITextureHandle_t TextureHandle( ITexture *texture, int frame = 0, int channel = 0 );
ShaderAPITextureHandle_t TextureDepthHandle( ITexture *texture ); // Borrowed attached depth, not the color/SRV handle.
ShaderAPITextureHandle_t TextureColorHandle( ITexture *texture );
ITexture &ErrorTexture();
void TextureReflectivity( ITexture &texture, Vector &reflect );
StandardTextureView ResolveStandardTexture( StandardTextureId_t id );
void RetainTexture( ITexture *texture );
void ReleaseTexture( ITexture *texture );

// Prepare backing generations and shader combos on the drained material lifecycle, not in a view.
void InitContactTargets();
void InitBounceTargets();
void RestoreContactShaders();
void RestoreBounceShaders();
void ReleaseContactShaders();
void ReleaseBounceShaders();
void ShutdownContactTargets();
void ShutdownBounceTargets();
IColorCorrectionSystem &ColorCorrectionInterface();

// Lightmaps (5). Producer allocates sort IDs and publishes the page table after updates drain.
// Handle changes require an immediate owner/transaction, not a repack of engine UVs.
void ShutdownLightmaps();
void ReleaseLightmapPages();
void RestoreLightmapPages();
void FlushLightmapPage( int page ); // Recording owner only, before sampling; metadata queries don't flush.
void SetLightmapFiltering( bool enabled );
LightmapAtlasView BorrowLightmapAtlas();
StandardTextureView ResolveLightmapTexture( StandardTextureId_t id, int page );

// Context and geometry (6). Context state belongs to its current recording owner; shader-util direct
// queries always use the immediate state. Current-context pointers are borrowed; creating one adds a ref.
bool InitContexts();
void ShutdownContexts();
IMatRenderContext *ImmediateContext();
IMatRenderContext *ThreadContext();
// Consumes one reference to context (null clears the TLS choice); transfers the previous reference.
IMatRenderContext *SetThreadContext( IMatRenderContext *context );
void ReleaseContextResources();
void RestoreContextResources();
void ResetImmediateState();
void SetImmediateFrameTime( float frameTime );
void SyncImmediateMatrices();
void SyncImmediateMatrix( MaterialMatrixMode_t mode );
int ImmediateLightmapPage();
StandardTextureView ImmediateLightmapTexture(); // User-defined page, not part of the lightmap atlas.
MorphFormat_t ImmediateMorphFormat();
bool ImmediateFullFrameDepthValid();
ITexture *ImmediateRenderTarget( int index );
void DrawImmediateClearQuad( unsigned char r, unsigned char g, unsigned char b, unsigned char a,
	bool clearColor, bool clearAlpha, bool clearDepth );
} // namespace materialsystem_mod
