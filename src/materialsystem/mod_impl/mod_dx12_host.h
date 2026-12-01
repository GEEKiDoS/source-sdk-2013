// Private material-system contract used by shaderapidx12, not by engine or game code.
#pragma once

#include "materialsystem/imaterial.h"
#include "shaderapi/ishaderdynamic.h"

namespace materialsystem_mod
{
inline constexpr char kDX12HostVersion[] = "MaterialSystemDX12Host002";

struct LightmapPageView
{
	int width, height;
	ShaderAPITextureHandle_t handle;
};

struct LightmapAtlasView
{
	const LightmapPageView *pages; // Indexed by engine page ID, not sort ID.
	int pageCount;
	uint64 generation; // Changes on repack and on handle-only restore.
	ShaderAPITextureHandle_t white, whiteBumped;
};

class IMaterialSystemDX12Host
{
public:
	// Recording owner only. The backend has installed the mesh/range; issue shader passes, not IMesh::Draw.
	virtual void DrawMaterial( IMaterial *material, VertexCompressionType_t compression ) = 0;

	// Outermost begin drains the producer prefix and borrows the immediate context. End restores the
	// actual prior thread policy and context; nested calls don't drain, swap contexts or change policy.
	virtual void BeginMaterialTransaction() = 0;
	virtual void EndMaterialTransaction() = 0;

	// Borrowed only while in the transaction and until the next atlas mutation. No ownership transfers.
	virtual LightmapAtlasView BorrowLightmapAtlas() const = 0;

	// Read by the recording owner at BeginFrame, after the material system selects the frame's mode.
	virtual bool IsQueuedRenderFrame() const = 0;
};
} // namespace materialsystem_mod
