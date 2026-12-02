//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Module singletons and the interfaces shaderapidx12 exposes to the material system.
//
//=============================================================================//

#include "shaderapi_dx12.h"
#include "shaderdevice_dx12.h"
#include "hardwareconfig_dx12.h"
#include "shadershadow_dx12.h"
#include "vballoctracker_dx12.h"
#include "queue_geometry_dx12.h"
#include "shaderapi/ipbrmaterialmode_dx12.h"
#include "tier1/interface.h"
#include <new>
#include <atomic>

namespace shaderapidx12
{
static CShaderDeviceMgrDX12 s_DeviceManager;
static CShaderDeviceDX12 &s_Device = *s_DeviceManager.Device();
static CHardwareConfigDX12 s_HardwareConfig;
static CShaderAPIDX12 s_ShaderAPI;
static CShaderShadowDX12 s_ShaderShadow;
static CVBAllocTrackerDX12 s_VBTracker;
static CLightingDX12 &s_Lighting = s_Device.Lighting();
static CHighresLightmapsDX12 &s_Highres = s_Device.Highres();

class CPbrMaterialModeDX12 final : public IPbrMaterialModeDX12
{
public:
	void Request( bool enabled ) override
	{
		m_Requested.store( enabled, std::memory_order_relaxed );
		m_Refresh.store( true, std::memory_order_relaxed );
	}
	bool Pending() const override
	{
		return m_Refresh.load( std::memory_order_relaxed ) ||
			m_Requested.load( std::memory_order_relaxed ) != Enabled();
	}
	bool Commit() override
	{
		const bool requested = m_Requested.load( std::memory_order_relaxed );
		const bool refresh = m_Refresh.exchange( false, std::memory_order_relaxed );
		return m_Committed.exchange( requested, std::memory_order_relaxed ) != requested || refresh;
	}
	bool Enabled() const override { return m_Committed.load( std::memory_order_relaxed ); }

private:
	std::atomic<bool> m_Requested{ true }, m_Committed{ true }, m_Refresh{ false };
};

static CPbrMaterialModeDX12 s_PbrMaterialMode;

class CQueueGeometryDX12 final : public IMatSysQueueGeometryDX12
{
public:
	size_t MeshSize() const override { return sizeof( CMeshDX12 ); }
	size_t MeshAlignment() const override { return alignof( CMeshDX12 ); }

	IMesh *Construct( void *storage, VertexFormat_t format ) override
	{
		return new ( storage ) CMeshDX12( format, 0, true,
		    []( void *, CMeshDX12 *mesh, int first, int count, const CPrimList *lists, int nLists )
		    {
			    s_ShaderAPI.DrawMaterialMesh( mesh, first, count, lists, nLists );
		    }, nullptr );
	}

	void Destroy( IMesh *mesh ) override { static_cast<CMeshDX12 *>( mesh )->~CMeshDX12(); }

	void SetData( IMesh &mesh, const QueuedMeshDataDX12 &data ) override
	{
		auto &native = static_cast<CMeshDX12 &>( mesh );
		native.Vertices().SetBorrowed( data.format, data.vertices, data.vertexCount );
		native.Indices().SetBorrowed( data.indexFormat, data.indices, data.indexCount );
	}

	void SetOverrides( IMesh &mesh, IMesh *vertices, IMesh *indices ) override
	{
		const bool valid = static_cast<CMeshDX12 &>( mesh ).OverrideBuffers( vertices, indices );
		Assert( valid );
		(void)valid;
	}

	IVertexBuffer *VertexBuffer( IMesh &mesh ) override { return &static_cast<CMeshDX12 &>( mesh ).DrawVertices(); }
	IIndexBuffer *IndexBuffer( IMesh &mesh ) override { return &static_cast<CMeshDX12 &>( mesh ).DrawIndices(); }
	void DrawRanges( IMesh &mesh, CPrimList *scratch, int count ) override
	{
		static_cast<CMeshDX12 &>( mesh ).DrawPreparedRanges( scratch, count );
	}
};

static CQueueGeometryDX12 s_QueueGeometry;

} // namespace shaderapidx12

using namespace shaderapidx12;

EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CShaderDeviceMgrDX12, IShaderDeviceMgr, SHADER_DEVICE_MGR_INTERFACE_VERSION, s_DeviceManager );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CShaderDeviceDX12, IShaderDevice, SHADER_DEVICE_INTERFACE_VERSION, s_Device );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CShaderAPIDX12, IShaderAPI, SHADERAPI_INTERFACE_VERSION, s_ShaderAPI );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CShaderAPIDX12, IShaderDynamicAPI, SHADERDYNAMIC_INTERFACE_VERSION, s_ShaderAPI );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CShaderAPIDX12, IShaderDynamicDX12, SHADERDYNAMICDX12_INTERFACE_VERSION, s_ShaderAPI );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CShaderShadowDX12, IShaderShadow, SHADERSHADOW_INTERFACE_VERSION, s_ShaderShadow );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CShaderShadowDX12, IShaderShadowDX12, SHADERSHADOWDX12_INTERFACE_VERSION,
    s_ShaderShadow );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CHardwareConfigDX12, IMaterialSystemHardwareConfig, MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION, s_HardwareConfig );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CVBAllocTrackerDX12, IVBAllocTracker, VB_ALLOC_TRACKER_INTERFACE_VERSION, s_VBTracker );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CShaderAPIDX12, IDebugTextureInfo, DEBUG_TEXTURE_INFO_VERSION, s_ShaderAPI );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CShaderAPIDX12, IShaderAPIDX12, SHADERAPIDX12_INTERFACE_VERSION, s_ShaderAPI );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CShaderAPIDX12, IMatSysBackendDX12, MATSYS_BACKEND_DX12_INTERFACE_VERSION, s_ShaderAPI );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CQueueGeometryDX12, IMatSysQueueGeometryDX12, kQueueGeometryVersion, s_QueueGeometry );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CShaderAPIDX12, IShaderAPIDX12ScreenSpace, SHADERAPIDX12_SCREENSPACE_INTERFACE_VERSION, s_ShaderAPI );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CShaderAPIDX12, IStudioDrawDX12, STUDIO_DRAW_DX12_INTERFACE_VERSION, s_ShaderAPI );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CShaderAPIDX12, IMatCasterDX12, MATCASTER_DX12_INTERFACE_VERSION, s_ShaderAPI );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CShaderAPIDX12, IMatSceneUploadDX12, MATSCENEUPLOAD_DX12_INTERFACE_VERSION, s_ShaderAPI );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CPbrMaterialModeDX12, IPbrMaterialModeDX12, PBR_MATERIAL_MODE_DX12_INTERFACE_VERSION, s_PbrMaterialMode );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CLightingDX12, IShaderAPIDX12Lighting, SHADERAPIDX12_LIGHTING_INTERFACE_VERSION, s_Lighting );
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CHighresLightmapsDX12, IShaderAPIDX12HighresLightmaps, SHADERAPIDX12_HIGHRES_INTERFACE_VERSION, s_Highres );

namespace shaderapidx12
{

//-----------------------------------------------------------------------------
// Purpose: Publishes the module singletons through the g_p* globals at static-init time
//-----------------------------------------------------------------------------
struct Initializer
{
	Initializer()
	{
		g_pShaderDeviceMgrDX12 = &s_DeviceManager;
		g_pHardwareConfigDX12 = &s_HardwareConfig;
		g_pShaderAPIDX12 = &s_ShaderAPI;
		g_pShaderShadowDX12 = &s_ShaderShadow;
	}
};

static Initializer s_Initializer;
} // namespace shaderapidx12
