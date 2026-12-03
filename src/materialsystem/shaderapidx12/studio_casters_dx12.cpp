// Recording-owner submission of studio shadow casters.
#include "shaderapi_dx12.h"
#include "shaderdevice_dx12.h"
#include "render_alloc_stats_dx12.h"
#include "../materialsystem_global.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/mod_impl/mod_dx12_host.h"
#include "materialsystem/itexture.h"
#include "materialsystem/ishadersystem_declarations.h"
#include "tier1/callqueue.h"
#include <algorithm>

namespace shaderapidx12
{
namespace
{
constexpr int kTaggedDraws = 16384;
constexpr int kTaggedFloats = 4 * 1024 * 1024;

ConVar r_dx12_caster_runs( "r_dx12_caster_runs", "1", FCVAR_NONE,
    "Reuse resolved bindings between compatible shadow caster groups." );

void AddCasterRefs( const CStudioCasterStrip &strip )
{
	if ( !strip.m_pDepthMaterial )
		return;
	strip.m_pAddOwnerRef( strip.m_pOwner );
	strip.m_pDepthMaterial->AddRef();
	if ( strip.m_pBaseTexture )
		strip.m_pBaseTexture->AddRef();
}

void ReleaseCasterRefs( const CStudioCasterStrip &strip )
{
	if ( !strip.m_pDepthMaterial )
		return;
	if ( strip.m_pBaseTexture )
		strip.m_pBaseTexture->Release();
	strip.m_pDepthMaterial->Release();
	strip.m_pReleaseOwnerRef( strip.m_pOwner );
}

bool SameCasterMaterial( const CStudioCasterStrip &a, const CStudioCasterStrip &b )
{
	if ( a.m_pDepthMaterial != b.m_pDepthMaterial || a.m_pBaseTexture != b.m_pBaseTexture ||
	    a.m_BaseTextureFrame != b.m_BaseTextureFrame || a.m_AlphaRef != b.m_AlphaRef ||
	    a.m_BoneWeights != b.m_BoneWeights || a.m_AlphaTest != b.m_AlphaTest || a.m_NoCull != b.m_NoCull ||
	    a.m_Sway.m_Mode != b.m_Sway.m_Mode || a.m_Sway.m_Static != b.m_Sway.m_Static )
		return false;
	if ( a.m_Sway.m_Mode )
		for ( const CStudioSwayParam &param : kStudioSwayParams )
			if ( a.m_Sway.*param.m_pValue != b.m_Sway.*param.m_pValue )
				return false;
	return true;
}

void SetStudioDepthVars( const CStudioCasterStrip &strip )
{
	IMaterial &material = *strip.m_pDepthMaterial;
	if ( strip.m_AlphaTest )
	{
		static unsigned baseToken, frameToken, refToken;
		material.FindVarFast( "$basetexture", &baseToken )->SetTextureValue( strip.m_pBaseTexture );
		material.FindVarFast( "$frame", &frameToken )->SetIntValue( strip.m_BaseTextureFrame );
		material.FindVarFast( "$alphatestreference", &refToken )->SetFloatValue( strip.m_AlphaRef );
	}
	if ( strip.m_Sway.m_Mode )
	{
		static unsigned staticToken;
		static unsigned tokens[ARRAYSIZE( kStudioSwayParams )];
		material.FindVarFast( "$treeswaystatic", &staticToken )->SetIntValue( strip.m_Sway.m_Static );
		for ( int i = 0; i < ARRAYSIZE( kStudioSwayParams ); ++i )
		{
			const CStudioSwayParam &param = kStudioSwayParams[i];
			material.FindVarFast( param.m_pName, &tokens[i] )->SetFloatValue( strip.m_Sway.*param.m_pValue );
		}
	}
}
} // namespace

void CShaderAPIDX12::InitializeCasterStorage()
{
	m_CasterBatch.instances.reset( new CasterInstanceRowsDX12 );
	m_CasterBatch.paletteStaging.EnsureCapacity( kCasterInstances * kCasterPaletteFloats );
	m_TaggedCasters.casters.Reserve( kTaggedCasters );
	m_CasterReplayStates.Reserve( kTaggedCasters );
	m_TaggedCasters.draws.EnsureCapacity( kTaggedDraws );
	m_TaggedCasters.rows.EnsureCapacity( kTaggedFloats );
	m_CasterVSBlock.bytes.EnsureCapacity( 128 );
	m_CasterPSBlock.bytes.EnsureCapacity( 32 );
}

bool CShaderAPIDX12::BeginShadowCasterBatch()
{
	CasterBatchDX12 &batch = m_CasterBatch;
	Assert( !batch.active && !batch.instanceCount );
	for ( int sway = 0; sway < ARRAYSIZE( batch.instancedVS ); ++sway )
		for ( int dynamic = 0; dynamic < ARRAYSIZE( batch.instancedVS[sway] ); ++dynamic )
		{
			// The instanced shader keeps DepthWrite's static combo offsets (16 * TREESWAY).
			batch.instancedVS[sway][dynamic] = ResolveNamedShader( "depthwrite_instanced_vs51", false, sway * 16, dynamic );
			if ( !batch.instancedVS[sway][dynamic] )
				return false;
		}
	batch.active = true;
	return true;
}

bool CShaderAPIDX12::SubmitCaster( const CStudioCasterStrip &strip, const matrix3x4_t *slots, int count )
{
	if ( !m_CasterBatch.active || !ShadowCasterPassActive() )
		return false;
	Assert( count > 0 && count <= int( kCasterPaletteBones ) );
	Assert( strip.m_pDepthMaterial && strip.m_pOwner );

	auto *mesh = static_cast<CMeshDX12 *>( strip.m_pMesh );
	if ( mesh->IsDynamic() || mesh->ColorMesh() || mesh->FlexMesh() )
		return false;
	const COwnerRenderAllocScopeDX12 allocationScope( RenderAllocDrawDX12 );
	const int vsDynamic = int( strip.m_Compressed ) + ( strip.m_BoneWeights ? 2 : 0 );
	const CasterDrawDX12 draw{
	    uint64( reinterpret_cast<uintptr_t>( strip.m_pMesh ) ), mesh, &mesh->DrawVertices(), &mesh->DrawIndices(),
	    0, 0, uint32( mesh->DrawVertices().WrittenCount() ), mesh->GetVertexFormat(),
	    strip.m_FirstIndex, strip.m_IndexCount, -1, vsDynamic, strip };
	COMPILE_TIME_ASSERT( sizeof( matrix3x4_t ) == 12 * sizeof( float ) );
	const int floats = count * 12;
	AddShadowCasterInstance( draw, slots->Base(), floats );
	RecordTaggedCasterDraw( draw, slots->Base(), floats );
	++m_DrawStats.shadowDraws;
	++m_DrawStats.passDraws[0];
	m_DrawStats.passTriangles[0] += strip.m_IndexCount / 3;
	++m_DrawStats.casterInstances;
	return true;
}

void CShaderAPIDX12::CaptureShadowCaster( uint64 meshToken, const CMeshDX12 *mesh, const VertexBindingDX12 &stream0,
    CIndexBufferDX12 *indices, int firstIndex, int indexCount )
{
	const int vsDynamicIndex = m_nVertexShaderIndex & 3;
	COMPILE_TIME_ASSERT( kCasterPaletteBones == NUM_MODEL_TRANSFORMS );
	const int rows = vsDynamicIndex & 2 ? clamp( MAX( m_nMaxBoneLoaded + 1, m_nMotionBoneRows ), 1,
	                                          int( kCasterPaletteBones ) ) :
	                                      1;
	const CasterDrawDX12 draw{
	    meshToken, mesh, stream0.buffer, indices, stream0.byteOffset, stream0.firstVertex, stream0.vertexCount,
	    stream0.format, firstIndex, indexCount, m_hActiveSnapshotId, vsDynamicIndex, {} };
	const float *transforms = m_VsFloat[VERTEX_SHADER_MODEL];
	float saved[kCasterPaletteFloats];
	if ( m_CasterBatch.instanceCount == kCasterInstances || m_CasterBatch.groupCount == kCasterGroups )
	{
		// A capacity flush can execute DepthWrite and change the API's model transform registers.
		memcpy( saved, transforms, rows * 12 * sizeof( float ) );
		transforms = saved;
	}
	AddShadowCasterInstance( draw, transforms, rows * 12 );
	RecordTaggedCasterDraw( draw, transforms, rows * 12 );
}

void CShaderAPIDX12::AddShadowCasterInstance( const CasterDrawDX12 &draw, const float *rows, int rowFloats )
{
	CasterBatchDX12 &batch = m_CasterBatch;
	if ( batch.instanceCount == kCasterInstances )
		FlushShadowCasterBatch( false );
	const bool exempt = m_CasterClipExempt;
	uint32 alphaBits;
	memcpy( &alphaBits, &draw.studio.m_AlphaRef, sizeof( alphaBits ) );
	const uint32 hash = Mix32HashFunctor()( uint32( draw.meshToken >> 4 ) ^ uint32( draw.firstIndex ) * 0x9E3779B1u ^
	    uint32( draw.indexCount ) * 0x85EBCA6Bu ^ ( uint32( draw.snapshot ) << 1 ) ^ uint32( draw.vsDynamicIndex ) ^
	    ( exempt ? 0xD1B54A35u : 0u ) ^ uint32( reinterpret_cast<uintptr_t>( draw.studio.m_pBaseTexture ) >> 4 ) ^
	    uint32( draw.studio.m_BaseTextureFrame ) * 0xC2B2AE35u ^ alphaBits );

	CasterGroupDX12 *group;
	for ( ;; )
	{
		uint32 slot = hash & ( kCasterGroupSlots - 1 );
		for ( ; batch.slots[slot]; slot = ( slot + 1 ) & ( kCasterGroupSlots - 1 ) )
		{
			CasterGroupDX12 &candidate = batch.groups[batch.slots[slot] - 1];
			if ( candidate.meshToken == draw.meshToken && candidate.firstIndex == draw.firstIndex &&
			    candidate.indexCount == draw.indexCount && candidate.snapshot == draw.snapshot &&
			    candidate.vsDynamicIndex == draw.vsDynamicIndex && candidate.skyClipExempt == exempt &&
			    SameCasterMaterial( candidate.studio, draw.studio ) )
				break;
		}
		if ( batch.slots[slot] )
		{
			group = &batch.groups[batch.slots[slot] - 1];
			break;
		}
		if ( batch.groupCount == kCasterGroups )
		{
			FlushShadowCasterBatch( false );
			continue;
		}
		group = &batch.groups[batch.groupCount];
		batch.slots[slot] = uint16( ++batch.groupCount );
		static_cast<CasterDrawDX12 &>( *group ) = draw;
		group->skyClipExempt = exempt;
		group->head = group->tail = 0xFFFF;
		group->count = 0;
		AddCasterRefs( draw.studio );
		break;
	}

	const uint16 instance = uint16( batch.instanceCount++ );
	auto &source = *batch.instances;
	if ( draw.vsDynamicIndex & 2 )
	{
		const uint32 palette = batch.paletteCount++;
		const uint32 first = palette * kCasterPaletteFloats;
		if ( source.palettes.Count() < int( first + kCasterPaletteFloats ) )
			source.palettes.SetCountNonDestructively( first + kCasterPaletteFloats );
		memcpy( &source.palettes[first], rows, rowFloats * sizeof( float ) );
		source.palette[instance] = uint16( palette );
	}
	else
		memcpy( source.rows[instance], rows, sizeof( source.rows[instance] ) );
	source.next[instance] = 0xFFFF;
	if ( group->tail == 0xFFFF )
		group->head = instance;
	else
		source.next[group->tail] = instance;
	group->tail = instance;
	++group->count;
}

void CShaderAPIDX12::RecordTaggedCasterDraw( const CasterDrawDX12 &draw, const float *rows, int rowFloats )
{
	TaggedCasterStateDX12 &tagged = m_TaggedCasters;
	if ( !tagged.active || !tagged.current.complete )
		return;
	if ( tagged.draws.Count() == kTaggedDraws || rowFloats > kTaggedFloats - tagged.rows.Count() )
	{
		tagged.current.complete = false;
		return;
	}
	TaggedCasterDrawDX12 &record = tagged.draws[tagged.draws.AddToTail()];
	static_cast<CasterDrawDX12 &>( record ) = draw;
	record.rowFirst = tagged.rows.Count();
	record.rowFloats = rowFloats;
	tagged.rows.AddMultipleToTail( rowFloats, rows );
	++tagged.current.count;
	AddCasterRefs( draw.studio );
}

void CShaderAPIDX12::ClearTaggedCasters()
{
	TaggedCasterStateDX12 &tagged = m_TaggedCasters;
	for ( const TaggedCasterDrawDX12 &draw : tagged.draws )
		ReleaseCasterRefs( draw.studio );
	tagged.draws.RemoveAll();
	tagged.rows.RemoveAll();
	tagged.casters.RemoveAll();
	tagged.active = false;
	tagged.frame = INT_MIN;
}

void CShaderAPIDX12::BeginTaggedCaster( uint64 key, int frame )
{
	TaggedCasterStateDX12 &tagged = m_TaggedCasters;
	if ( tagged.frame != frame )
	{
		ClearTaggedCasters();
		tagged.frame = frame;
	}
	tagged.active = true;
	tagged.key = key;
	tagged.current = TaggedCasterDX12();
	tagged.current.first = tagged.draws.Count();
	tagged.current.complete = m_CasterBatch.active && tagged.casters.Count() < kTaggedCasters;
}

bool CShaderAPIDX12::EndTaggedCaster()
{
	TaggedCasterStateDX12 &tagged = m_TaggedCasters;
	if ( !tagged.active )
		return false;
	tagged.active = false;
	if ( tagged.current.complete )
		tagged.casters.Insert( tagged.key, tagged.current );
	else if ( tagged.current.count )
	{
		const int first = tagged.current.first;
		tagged.rows.SetCountNonDestructively( tagged.draws[first].rowFirst );
		for ( int i = first; i < tagged.draws.Count(); ++i )
			ReleaseCasterRefs( tagged.draws[i].studio );
		tagged.draws.SetCountNonDestructively( first );
	}
	return tagged.current.complete;
}

void CShaderAPIDX12::ReplayTaggedCaster( uint64 key )
{
	TaggedCasterStateDX12 &tagged = m_TaggedCasters;
	const UtlHashHandle_t handle = tagged.casters.Find( key );
	if ( handle == tagged.casters.InvalidHandle() || !m_CasterBatch.active )
	{
		++m_DrawStats.casterReplayMisses;
		return;
	}
	const COwnerRenderAllocScopeDX12 allocationScope( RenderAllocDrawDX12 );
	const TaggedCasterDX12 &caster = tagged.casters[handle];
	for ( uint32 i = 0; i < caster.count; ++i )
	{
		const TaggedCasterDrawDX12 &draw = tagged.draws[caster.first + i];
		// Sky clipping belongs to the destination chart, not the capture.
		AddShadowCasterInstance( draw, &tagged.rows[draw.rowFirst], draw.rowFloats );
	}
	m_DrawStats.casterReplays += caster.count;
}

bool CShaderAPIDX12::ShadowCasterPassActive() const
{
	return m_hRenderTarget == SHADER_RENDERTARGET_NONE && GetPassState().pass == RenderPassDX12::DepthOnly;
}

void CShaderAPIDX12::BeginCasterDepth( ITexture *clipMap, int chartX, int chartY, float bias )
{
	struct ClipCommand final : CFunctor
	{
		ClipCommand( CShaderAPIDX12 &owner, ITexture *texture, int x, int y, float bias )
		    : owner( owner ), texture( texture ), x( x ), y( y ), bias( bias )
		{
			if ( texture )
				texture->AddRef();
		}

		~ClipCommand()
		{
			if ( texture )
				texture->Release();
		}

		int AddRef() override { return ++refs; }

		int Release() override
		{
			const int remaining = --refs;
			if ( !remaining )
				this->~ClipCommand();
			return remaining;
		}

		void operator()() override { owner.ApplyCasterDepth( texture, x, y, bias ); }

		CShaderAPIDX12 &owner;
		ITexture *texture;
		int x, y;
		float bias;
		CInterlockedInt refs{ 1 };
	};

	CMatRenderContextPtr context( g_pMaterialSystem );
	context->Flush( false );
	if ( ICallQueue *queue = context->GetCallQueue() )
	{
		void *storage = context->LockRenderData( sizeof( ClipCommand ) );
		if ( !storage )
			Error( "Shadow caster render-data pool exhausted\n" );
		auto *command = new ( storage ) ClipCommand( *this, clipMap, chartX, chartY, bias );
		queue->QueueFunctor( command );
		command->Release();
		context->UnlockRenderData( storage );
	}
	else
		ApplyCasterDepth( clipMap, chartX, chartY, bias );
}

void CShaderAPIDX12::ApplyCasterDepth( ITexture *clipMap, int x, int y, float bias )
{
	Assert( ShadowCasterPassActive() && !m_CasterClip.texture );
	m_pDevice->BeginGpuStage( CShaderDeviceDX12::GpuShadowDepth );
	if ( !clipMap )
		return;
	clipMap->AddRef();
	m_CasterClip.texture = clipMap;
	m_CasterClip.pixel = ResolveNamedShader( "shadow_sky_clip_ps51", true, 0, 0 );
	m_CasterClip.data = { { float( x ), float( y ) }, bias, 1.f };
	if ( !m_CasterClip.pixel )
		m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_SHADER_UNAVAILABLE );
	++m_nPipelineMemoEpoch;
}

void CShaderAPIDX12::EndCasterDepth()
{
	CMatRenderContextPtr context( g_pMaterialSystem );
	context->Flush( false );
	if ( ICallQueue *queue = context->GetCallQueue() )
		queue->QueueCall( this, &CShaderAPIDX12::EndCasterDepthOnOwner );
	else
		EndCasterDepthOnOwner();
}

void CShaderAPIDX12::EndCasterDepthOnOwner()
{
	Assert( ShadowCasterPassActive() && !m_CasterBatch.active );
	if ( m_CasterClip.texture )
		m_CasterClip.texture->Release();
	m_CasterClip = {};
	m_CasterClipExempt = false;
	++m_nPipelineMemoEpoch;
	m_pDevice->EndGpuStage( CShaderDeviceDX12::GpuShadowDepth );
}

bool CShaderAPIDX12::PrepareCasterClipDraw( CPipelineCacheDX12::BindingInputDX12 &input )
{
	auto &clip = m_CasterClip;
	if ( !clip.texture )
		return true;
	const uint64 fence = m_pDevice->NextFenceValue();
	if ( !m_Pipeline.ReserveResourceDescriptors( DX12_SCREENSPACE_TABLE_COUNT + 8 + DX12_PBR_TABLE_COUNT +
	             DX12_PROBE_TABLE_COUNT + DX12_SCREENSPACE_TABLE_COUNT + 32 + 16,
	         fence ) )
		return false;
	if ( clip.fence != fence )
	{
		clip.constants[0] = clip.constants[1] = 0;
		clip.table = {};
		clip.fence = fence;
	}
	if ( !clip.table.count || clip.table.generation != m_Pipeline.ResourceHeapGeneration() )
	{
		ResolvedComputeViewDX12 view;
		if ( !m_pMaterialHost->ResolveTextureView( clip.texture, {}, false, view ) )
			return false;
		m_Pipeline.RetainExternalResource( view.resource, fence );
		CResourceStateRefDX12( view.resource, view.firstSubresource, *view.states ).Transition( *m_pDevice->CommandList(), view.readState );
		ID3D12Device *device = m_pDevice->NativeDevice();
		clip.table = m_Pipeline.AllocateTransientResources( DX12_SCREENSPACE_TABLE_COUNT, fence );
		if ( clip.table.count != DX12_SCREENSPACE_TABLE_COUNT )
			return false;
		const UINT stride = device->GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
		for ( UINT slot = 0; slot < DX12_SCREENSPACE_TABLE_COUNT; ++slot )
		{
			const bool sky = slot == DX12_SCREENSPACE_T_SHADOW_SKY_CLIP;
			const D3D12_SHADER_RESOURCE_VIEW_DESC srv = sky ? view.srv : CPipelineCacheDX12::ScreenSpaceNullSrvDesc( slot );
			device->CreateShaderResourceView( sky ? view.resource : nullptr, &srv, { clip.table.cpu.ptr + slot * SIZE_T( stride ) } );
		}
	}
	auto &address = clip.constants[m_CasterClipExempt];
	if ( !address )
	{
		clip.data.enabled = m_CasterClipExempt ? 0.f : 1.f;
		if ( !m_Pipeline.UploadTransient( &clip.data, sizeof( clip.data ), 256, 256, fence, address ) )
			return false;
	}
	input.screenSpaceTable = clip.table;
	input.shadowSkyClipConstants = address;
	return true;
}

void CShaderAPIDX12::SubmitCasterControl( CasterControl op, uint64 key, int frame )
{
	struct Command final : CFunctor
	{
		Command( CShaderAPIDX12 &owner, CasterControl op, uint64 key, int frame )
		    : owner( owner ), op( op ), key( key ), frame( frame ) {}

		int AddRef() override { return ++refs; }

		int Release() override
		{
			const int remaining = --refs;
			if ( !remaining )
				this->~Command();
			return remaining;
		}

		void operator()() override { owner.ExecuteCasterControl( op, key, frame ); }

		CShaderAPIDX12 &owner;
		CInterlockedInt refs{ 1 };
		CasterControl op;
		uint64 key;
		int frame;
	};

	CMatRenderContextPtr context( g_pMaterialSystem );
	context->Flush( false );
	if ( ICallQueue *queue = context->GetCallQueue() )
	{
		void *storage = context->LockRenderData( sizeof( Command ) );
		if ( !storage )
			Error( "Shadow caster render-data pool exhausted\n" );
		auto *command = new ( storage ) Command( *this, op, key, frame );
		queue->QueueFunctor( command );
		command->Release();
		context->UnlockRenderData( storage );
	}
	else
		ExecuteCasterControl( op, key, frame );
}

void CShaderAPIDX12::ExecuteCasterControl( CasterControl op, uint64 key, int frame )
{
	Assert( ShadowCasterPassActive() );
	switch ( op )
	{
	case CasterControl::BatchBegin:
		if ( !BeginShadowCasterBatch() )
			m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_SHADER_UNAVAILABLE );
		return;
	case CasterControl::BatchEnd:
		FlushShadowCasterBatch( true );
		return;
	case CasterControl::CaptureBegin:
		BeginTaggedCaster( key, frame );
		return;
	case CasterControl::Replay:
		ReplayTaggedCaster( key );
		return;
	case CasterControl::ClipExempt:
	case CasterControl::ClipEnabled:
		m_CasterClipExempt = op == CasterControl::ClipExempt;
		return;
	case CasterControl::CaptureEnd:
		break;
	}

	const auto &tagged = m_TaggedCasters;
	if ( !tagged.active )
		return;
	const uint8 state = EndTaggedCaster() ? 1 : 2;
	AUTO_LOCK( m_CasterReplayMutex );
	if ( m_CasterReplayFrame != tagged.frame )
	{
		m_CasterReplayFrame = tagged.frame;
		m_CasterReplayStates.RemoveAll();
	}
	if ( m_CasterReplayStates.Count() < kTaggedCasters )
		m_CasterReplayStates.Insert( tagged.key, state );
}

void CShaderAPIDX12::BeginCasterBatch()
{
	SubmitCasterControl( CasterControl::BatchBegin );
}

void CShaderAPIDX12::EndCasterBatch()
{
	SubmitCasterControl( CasterControl::BatchEnd );
}

void CShaderAPIDX12::SetCasterClipExempt( bool exempt )
{
	SubmitCasterControl( exempt ? CasterControl::ClipExempt : CasterControl::ClipEnabled );
}

void CShaderAPIDX12::BeginCasterCapture( uint64 key, int frame )
{
	SubmitCasterControl( CasterControl::CaptureBegin, key, frame );
}

void CShaderAPIDX12::EndCasterCapture()
{
	SubmitCasterControl( CasterControl::CaptureEnd );
}

void CShaderAPIDX12::ReplayCaster( uint64 key )
{
	SubmitCasterControl( CasterControl::Replay, key );
}

int CShaderAPIDX12::CasterReplayState( uint64 key, int frame )
{
	AUTO_LOCK( m_CasterReplayMutex );
	if ( frame != m_CasterReplayFrame )
		return 0;
	const auto found = m_CasterReplayStates.Find( key );
	return found == m_CasterReplayStates.InvalidHandle() ? 0 : m_CasterReplayStates[found];
}

void CShaderAPIDX12::ResetCasterReplay()
{
	AUTO_LOCK( m_CasterReplayMutex );
	m_CasterReplayStates.RemoveAll();
	m_CasterReplayFrame = INT_MIN;
}

void CShaderAPIDX12::FlushCasterBatch()
{
	if ( !m_CasterBatch.active )
		return;
	if ( m_TaggedCasters.active )
		m_TaggedCasters.current.complete = false;
	FlushShadowCasterBatch( false );
}

void CShaderAPIDX12::ClearStudioCasters()
{
	ClearCasterBatch();
	m_CasterBatch.active = false;
	if ( m_CasterClip.texture )
		m_CasterClip.texture->Release();
	m_CasterClip = {};
	m_CasterClipExempt = false;
	ClearTaggedCasters();
	ResetCasterReplay();
}

void CShaderAPIDX12::ClearCasterBatch()
{
	CasterBatchDX12 &batch = m_CasterBatch;
	for ( uint32 i = 0; i < batch.groupCount; ++i )
		ReleaseCasterRefs( batch.groups[i].studio );
	batch.groupCount = batch.instanceCount = batch.paletteCount = 0;
	batch.lastSnapshot = -1;
	memset( batch.slots, 0, sizeof( batch.slots ) );
}

void CShaderAPIDX12::FlushShadowCasterBatch( bool close )
{
	CasterBatchDX12 &batch = m_CasterBatch;
	if ( !batch.instanceCount )
	{
		if ( close )
			batch.active = false;
		return;
	}
	const COwnerRenderAllocScopeDX12 allocationScope( RenderAllocDrawDX12 );
	constexpr unsigned rigidStride = sizeof( batch.staging[0] ), paletteStride = kCasterPaletteFloats * sizeof( float );
	const unsigned rigidBytes = ( batch.instanceCount - batch.paletteCount ) * rigidStride;
	const unsigned skinnedBytes = batch.paletteCount * paletteStride;
	BeginPreparedCasterRange( rigidBytes + skinnedBytes );
	D3D12_GPU_VIRTUAL_ADDRESS rigidBase = 0, skinnedBase = 0;
	if ( m_PreparedRange )
	{
		m_PreparedRange->instances.swap( batch.instances );
		rigidBase = m_PreparedRange->uploadBase;
		skinnedBase = rigidBase + rigidBytes;
		unsigned rigid = 0, skinned = 0;
		for ( unsigned i = 0; i < batch.groupCount; ++i )
		{
			auto &group = batch.groups[i];
			const bool skin = ( group.vsDynamicIndex & 2 ) != 0;
			auto &first = skin ? skinned : rigid;
			group.first = first;
			first += group.count;
			const unsigned offset = skin ? rigidBytes + group.first * paletteStride : group.first * rigidStride;
			m_PreparedRange->copies[i] = { offset, group.head, skin };
		}
		m_PreparedRange->copyCount = batch.groupCount;
	}
	else
	{
		const auto &source = *batch.instances;
		unsigned rigid = 0, skinned = 0;
		if ( batch.paletteStaging.Count() < int( batch.paletteCount * kCasterPaletteFloats ) )
			batch.paletteStaging.SetCountNonDestructively( batch.paletteCount * kCasterPaletteFloats );
		for ( unsigned i = 0; i < batch.groupCount; ++i )
		{
			auto &group = batch.groups[i];
			if ( group.vsDynamicIndex & 2 )
			{
				group.first = skinned;
				for ( uint16 j = group.head; j != 0xffff; j = source.next[j] )
					memcpy( &batch.paletteStaging[skinned++ * kCasterPaletteFloats],
					    &source.palettes[source.palette[j] * kCasterPaletteFloats], paletteStride );
			}
			else
			{
				group.first = rigid;
				for ( uint16 j = group.head; j != 0xffff; j = source.next[j] )
					memcpy( batch.staging[rigid++], source.rows[j], rigidStride );
			}
		}
		const uint64_t fence = m_pDevice->NextFenceValue();
		if ( ( rigid && !m_Pipeline.UploadTransient( batch.staging, rigidBytes, rigidBytes, D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT, fence, rigidBase ) ) ||
		    ( skinned && !m_Pipeline.UploadTransient( batch.paletteStaging.Base(), skinnedBytes, skinnedBytes, D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT, fence, skinnedBase ) ) )
		{
			m_pDevice->Lighting().FailRecording( SHADOWMAP_ERR_RESIDENCY );
			ClearCasterBatch();
			batch.active = !close;
			return;
		}
	}

	const StateSnapshot_t savedSnapshot = m_hActiveSnapshotId;
	IMaterial *savedMaterial = m_pBoundMaterial;
	const VertexShaderHandle_t savedVS = m_hBoundVS;
	const PixelShaderHandle_t savedPS = m_hBoundPS;
	const bool savedNamedVS = m_bBoundVertexShaderIsNamed, savedNamedPS = m_bBoundPixelShaderIsNamed;
	NamedShaderComboDX12 *const savedVSCombo = m_BoundNamedCombos[0], *const savedPSCombo = m_BoundNamedCombos[1];
	const int savedVSIndex = m_nVertexShaderIndex, savedPSIndex = m_nPixelShaderIndex;
	const int savedWeights = m_nBoneCount, savedBoneRows = m_nMotionBoneRows, savedMaxBone = m_nMaxBoneLoaded;
	const ShaderAPITextureHandle_t savedTexture = m_BoundTextures[0];
	const bool savedExempt = m_CasterClipExempt;
	CRefPtr<IMatRenderContext> context;
	IMaterial *savedContextMaterial = nullptr, *boundDepth = nullptr;
	float savedVSConstants[8][4], savedPSConstants[2][4];
	const auto swapBlock = []( NativeCBufferSlotDX12 &a, NativeCBufferSlotDX12 &b )
	{
		using std::swap;
		a.bytes.Swap( b.bytes );
		swap( a.legacyMap, b.legacyMap );
		swap( a.layoutHash, b.layoutHash );
		swap( a.version, b.version );
		swap( a.byteSize, b.byteSize );
		swap( a.mirrorVersions, b.mirrorVersions );
		swap( a.written, b.written );
	};
	batch.active = false;

	// Preserve the batch's original group order. A new material run resolves the actual depth shader and cutout inputs.
	uint16 order[kCasterGroups];
	for ( uint32 i = 0; i < batch.groupCount; ++i )
		order[i] = uint16( i );
	std::sort( order, order + batch.groupCount,
	    [&]( uint16 a, uint16 b )
	    {
		    return CasterRunKeyLess( batch.groups[a], batch.groups[b] );
	    } );
	const CasterGroupDX12 *runFirst = nullptr;
	// Partition after instancing and sorting: changing collection capacity would break grouping across jobs.
	// The first job fills the fence-owned transform slice for all groups, including later segments.
	const unsigned jobs = ( batch.groupCount + 127 ) / 128;
	const unsigned groupsPerJob = m_PreparedRange ? ( batch.groupCount + jobs - 1 ) / jobs : batch.groupCount;
	unsigned nextJob = groupsPerJob;
	for ( uint32 i = 0; i < batch.groupCount; ++i )
	{
		if ( i == nextJob )
		{
			FinishPreparedModelRange();
			BeginPreparedCasterRange( 0 );
			runFirst = nullptr;
			nextJob += groupsPerJob;
		}
		const CasterGroupDX12 &group = batch.groups[order[i]];
		m_CasterEmit.instances = group.count;
		m_CasterEmit.transforms = group.vsDynamicIndex & 2 ?
		    skinnedBase + group.first * paletteStride :
		    rigidBase + group.first * rigidStride;
		m_CasterEmit.vertexShader = batch.instancedVS[group.studio.m_Sway.m_Mode][group.vsDynamicIndex];
		if ( group.studio.m_pDepthMaterial )
		{
			// The stage-3 packet already froze the depth material inputs. A single-pass no-sway range can share
			// the preceding resolved draw: geometry and the instance SRV are its only varying arguments.
			// Keep the real material path for time-varying sway and for material, layout or pass changes.
			if ( m_PreparedRange && runFirst && runFirst->studio.m_pDepthMaterial && r_dx12_caster_runs.GetBool() &&
			    !group.studio.m_Sway.m_Mode && !CasterRunKeyLess( *runFirst, group ) &&
			    runFirst->mesh->PrimitiveType() == group.mesh->PrimitiveType() &&
			    SameCasterMaterial( runFirst->studio, group.studio ) )
			{
				VertexBindingDX12 streams[16]{};
				streams[0] = { group.vertices, group.byteOffset, group.firstVertex, group.vertexCount, 1, group.format };
				m_CasterEmit.active = true;
				const bool emitted = ContinueCasterRun( streams, group );
				m_CasterEmit.active = false;
				if ( emitted )
				{
					++m_DrawStats.casterRunDraws;
					++m_DrawStats.casterInstancedDraws;
					continue;
				}
			}
			if ( !context )
			{
				context = g_pMaterialSystem->GetRenderContext();
				savedContextMaterial = context->GetCurrentMaterial();
				// DepthWrite writes VS c50–57 and PS c0–1, plus their native b2/b1 equivalents.
				memcpy( savedVSConstants, &m_VsFloat[50], sizeof( savedVSConstants ) );
				memcpy( savedPSConstants, m_PsFloat, sizeof( savedPSConstants ) );
				swapBlock( m_CasterVSBlock, m_NativeVSBlocks[0] );
				swapBlock( m_CasterPSBlock, m_NativePSBlocks[0] );
			}
			SetStudioDepthVars( group.studio );
			if ( boundDepth != group.studio.m_pDepthMaterial )
			{
				boundDepth = group.studio.m_pDepthMaterial;
				// Procedural materials returned by stock can be queue-friendly wrappers.
				context->Bind( boundDepth );
			}
			SetNumBoneWeights( group.studio.m_BoneWeights );
			m_CasterClipExempt = group.skyClipExempt;
			const unsigned before = m_PreparedRange ? m_PreparedRange->count : 0;
			m_CasterEmit.runReady = false;
			m_CasterEmit.active = true;
			group.studio.m_pMesh->Draw( group.firstIndex, group.indexCount );
			m_CasterEmit.active = false;
			runFirst = m_PreparedRange && m_CasterEmit.runReady && m_PreparedRange->count == before + 1 ?
			    &group :
			    nullptr;
		}
		else
		{
			VertexBindingDX12 streams[16]{};
			streams[0] = { group.vertices, group.byteOffset, group.firstVertex, group.vertexCount, 1, group.format };
			m_CasterEmit.active = true;
			if ( runFirst && r_dx12_caster_runs.GetBool() && !CasterRunKeyLess( *runFirst, group ) &&
			    ContinueCasterRun( streams, group ) )
			{
				++m_DrawStats.casterRunDraws;
			}
			else
			{
				m_CasterEmit.runReady = false;
				m_CasterClipExempt = group.skyClipExempt;
				BeginPass( group.snapshot );
				m_nVertexShaderIndex = group.vsDynamicIndex;
				DrawBuffers( streams, group.indices, 0, MATERIAL_TRIANGLES, group.firstIndex, group.indexCount, true,
				    group.meshToken, group.mesh );
				runFirst = m_CasterEmit.runReady ? &group : nullptr;
			}
			m_CasterEmit.active = false;
		}
		++m_DrawStats.casterInstancedDraws;
	}
	FinishPreparedModelRange();
	m_CasterEmit = {};
	if ( context )
	{
		if ( savedContextMaterial )
			context->Bind( savedContextMaterial );
		swapBlock( m_CasterVSBlock, m_NativeVSBlocks[0] );
		swapBlock( m_CasterPSBlock, m_NativePSBlocks[0] );
		memcpy( &m_VsFloat[50], savedVSConstants, sizeof( savedVSConstants ) );
		memcpy( m_PsFloat, savedPSConstants, sizeof( savedPSConstants ) );
		++m_ConstantVersions[0];
		++m_ConstantVersions[3];
	}
	Bind( savedMaterial );
	if ( savedSnapshot >= 0 )
		BeginPass( savedSnapshot );
	else
	{
		m_hActiveSnapshotId = savedSnapshot;
		m_ActiveSnapshot = {};
		m_bFogDirty = true;
	}
	m_hBoundVS = savedVS;
	m_hBoundPS = savedPS;
	m_bBoundVertexShaderIsNamed = savedNamedVS;
	m_bBoundPixelShaderIsNamed = savedNamedPS;
	m_BoundNamedCombos[0] = savedVSCombo;
	m_BoundNamedCombos[1] = savedPSCombo;
	m_nVertexShaderIndex = savedVSIndex;
	m_nPixelShaderIndex = savedPSIndex;
	m_bNamedVertexShaderDirty = !m_ActiveSnapshot.vertexShaderName.empty();
	m_bNamedPixelShaderDirty = !m_ActiveSnapshot.pixelShaderName.empty();
	m_nBoneCount = savedWeights;
	m_nMotionBoneRows = savedBoneRows;
	m_nMaxBoneLoaded = savedMaxBone;
	BindTexture( SHADER_SAMPLER0, savedTexture );
	m_CasterClipExempt = savedExempt;
	ClearCasterBatch();
	batch.active = !close;
}

bool CShaderAPIDX12::CasterRunKeyLess( const CasterGroupDX12 &a, const CasterGroupDX12 &b )
{
	if ( bool( a.studio.m_pDepthMaterial ) != bool( b.studio.m_pDepthMaterial ) )
		return b.studio.m_pDepthMaterial != nullptr;
	if ( a.snapshot != b.snapshot )
		return a.snapshot < b.snapshot;
	if ( a.vsDynamicIndex != b.vsDynamicIndex )
		return a.vsDynamicIndex < b.vsDynamicIndex;
	if ( a.format != b.format )
		return a.format < b.format;
	return a.skyClipExempt < b.skyClipExempt;
}
} // namespace shaderapidx12
