//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Depth-prepass replay of static props (experimental, client cvar r_dx12_prop_prepass_replay).
//
//          The prepass submits every opaque prop through the engine a second time: static-prop manager, model render,
//          studiorender, the material system and the PBR shader's dynamic state, all to redraw depth. A capture stores
//          what that path left in the shader API for one prepass draw of a PBR model material (mesh streams, snapshot,
//          shader indices, textures, the two material blocks, the model matrix); replay restores it and calls
//          DrawBuffers, which resolves the pipeline and bindings exactly as it does for an engine draw.
//
//          Depth only: nothing here depends on lights, the eye or fog. The one live input is tree sway (time and wind in
//          vertex register 217), which replay refreshes from the frame's rendering parameters.
//
//=============================================================================//

#include "shaderapi_dx12.h"
#include "shaderdevice_dx12.h"
#include "materialsystem/ishadersystem_declarations.h"
#include "renderparm.h"
#include "tier0/dbg.h"
#include <cstring>

namespace shaderapidx12
{
namespace
{
// Byte offset of a whole float register inside a native block, or -1.
int LegacyFloatOffset( const dx12native::NativeCBufferLegacyMapDX12 *map, unsigned reg, uint32 byteSize )
{
	for ( uint32 i = 0; map && i < map->entryCount; ++i )
	{
		const dx12native::NativeCBufferLegacyEntryDX12 &entry = map->entries[i];
		if ( entry.bank != dx12native::kLegacyFloat || entry.elementBytes != 16 || entry.component ||
			( entry.elementCount != 1 && entry.srcStride != 16 ) || reg < entry.reg || reg >= unsigned( entry.reg ) + entry.elementCount )
			continue;
		const uint32 offset = entry.byteOffset + ( reg - entry.reg ) * 16;
		return offset + 16 <= byteSize ? int( offset ) : -1;
	}
	return -1;
}
} // namespace

const volatile uint32 *CShaderAPIDX12::PrepassPropStatus()
{
	AUTO_LOCK( m_ScreenSpacePackets.mutex );
	if ( !m_PropPrepass.status )
	{
		m_PropPrepass.status.reset( new std::atomic<uint32>[kPrepassPropSlots] );
		for ( uint32 i = 0; i < kPrepassPropSlots; ++i )
			m_PropPrepass.status[i].store( 0, std::memory_order_relaxed );
	}
	static_assert( sizeof( std::atomic<uint32> ) == sizeof( uint32 ), "status words are read as plain uint32" );
	return reinterpret_cast<const volatile uint32 *>( m_PropPrepass.status.get() );
}

// Receiver variants are part of a material's snapshot; a capture made under another generation names stale snapshots.
uint64 CShaderAPIDX12::PropPrepassStamp() const
{
	uint64 nativeGeneration = 0;
	m_pDevice->Highres().PublishedState( &nativeGeneration );
	return ( nativeGeneration << 32 ) ^ m_pDevice->Lighting().ReceiverFeatureGeneration();
}

void CShaderAPIDX12::InvalidatePropPrepass()
{
	PropPrepassDX12 &props = m_PropPrepass;
	props.capturing = false;
	props.pending = {};
	if ( !props.live )
		return;
	for ( size_t i = 0; i < props.slots.size(); ++i )
		if ( props.slots[i] )
		{
			props.status[i].store( 0, std::memory_order_relaxed );
			props.slots[i].reset();
		}
	props.live = 0;
}

//-----------------------------------------------------------------------------
// Purpose: Called by DrawBuffers for each prepass draw inside a capture bracket
//-----------------------------------------------------------------------------
void CShaderAPIDX12::CapturePropPrepassDraw( const VertexBindingDX12 ( &streams )[16], CIndexBufferDX12 *indices, size_t indexOffset,
	MaterialPrimitiveType_t primitive, int firstIndex, int indexCount, bool meshStreams, uint64 meshToken, const CMeshDX12 *mesh )
{
	PropPrepassSlotDX12 &slot = m_PropPrepass.pending;
	static const InternedNameDX12 modelVS = InternShaderNameDX12( "pbr_model_vs51" ), modelPS = InternShaderNameDX12( "pbr_model_ps51" );
	// Only what this file knows how to restore: a rigid static mesh drawn by the PBR model shader.
	bool eligible = meshStreams && mesh && indices && !indexOffset && !indices->IsDynamic() && m_pBoundMaterial && m_hActiveSnapshotId >= 0 &&
		m_ActiveSnapshot.vertexShaderName == modelVS && m_ActiveSnapshot.pixelShaderName == modelPS &&
		m_nBoneCount == 0 && !m_bMorphing && !m_Deformations.Count() && m_hBoundGS == GEOMETRY_SHADER_HANDLE_INVALID &&
		streams[0].buffer && !streams[0].buffer->IsDynamic() && streams[0].repetitions == 1 &&
		( !streams[1].buffer || !streams[1].buffer->IsDynamic() ) && m_NativeVSBlocks[0].written && m_NativePSBlocks[0].written &&
		!m_pBoundMaterial->HasProxy(); // a proxy may animate the alpha-tested texture or a vertex parameter
	for ( unsigned i = 2; eligible && i < 16; ++i )
		eligible = !streams[i].buffer;
	if ( !eligible )
	{
		slot.ineligible = true;
		return;
	}
	slot.draws.emplace_back();
	PropPrepassDrawDX12 &draw = slot.draws.back();
	draw.streams[0] = streams[0];
	draw.streams[1] = streams[1];
	draw.indices = indices;
	draw.mesh = mesh;
	draw.meshToken = meshToken;
	draw.material = m_pBoundMaterial;
	draw.firstIndex = firstIndex;
	draw.indexCount = indexCount;
	draw.vertexIndex = m_nVertexShaderIndex;
	draw.pixelIndex = m_nPixelShaderIndex;
	draw.primitive = primitive;
	draw.snapshot = m_hActiveSnapshotId;
	draw.cull = m_CullMode;
	draw.unusedFields = m_nUnusedVertexFields;
	memcpy( draw.unusedCoordinates, m_UnusedTextureCoordinates, sizeof( draw.unusedCoordinates ) );
	memcpy( draw.textures, m_BoundTextures, sizeof( draw.textures ) );
	draw.model = m_Matrices[MATERIAL_MODEL];
	const NativeCBufferSlotDX12 *sources[2] = { &m_NativeVSBlocks[0], &m_NativePSBlocks[0] };
	for ( unsigned i = 0; i < 2; ++i )
	{
		PropPrepassDrawDX12::Block &block = draw.blocks[i];
		block.legacyMap = sources[i]->legacyMap;
		block.layoutHash = sources[i]->layoutHash;
		block.size = sources[i]->byteSize;
		block.offset = uint32( slot.bytes.size() );
		slot.bytes.insert( slot.bytes.end(), sources[i]->bytes.Base(), sources[i]->bytes.Base() + block.size );
	}
	draw.swayOffset = LegacyFloatOffset( draw.blocks[0].legacyMap, VERTEX_SHADER_SHADER_SPECIFIC_CONST_13, draw.blocks[0].size );
	if ( draw.swayOffset >= 0 )
	{
		float row[4];
		memcpy( row, slot.bytes.data() + draw.blocks[0].offset + draw.swayOffset, sizeof( row ) );
		const Vector &wind = m_RenderingVectors[VECTOR_RENDERPARM_WIND_DIRECTION];
		draw.swayTime = row[0] == m_RenderingFloats[FLOAT_RENDERPARM_L4D2_CURRENT_TIME];
		draw.swayWind = row[1] == wind.x && row[2] == wind.y;
	}
}

//-----------------------------------------------------------------------------
// Purpose: Opens or closes a capture bracket around one prop's engine prepass draw. Closing publishes the slot;
//          with verify it first compares the fresh capture with the stored one.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ReplayPropPrepassCapture( uint32 slotIndex, uint32 epoch, bool begin, bool verify )
{
	PropPrepassDX12 &props = m_PropPrepass;
	FlushBufferedPrimitives();
	if ( begin )
	{
		props.pending = {};
		// Outside the prepass nothing is captured, and an empty capture must not read as "this prop draws nothing".
		props.capturing = m_bDepthPrepass && props.status && slotIndex < kPrepassPropSlots;
		props.captureSlot = slotIndex;
		props.verifying = verify;
		return;
	}
	if ( !props.capturing || props.captureSlot != slotIndex )
		return;
	props.capturing = false;
	if ( props.slots.size() <= slotIndex )
		props.slots.resize( slotIndex + 1 );
	std::unique_ptr<PropPrepassSlotDX12> &stored = props.slots[slotIndex];
	PropPrepassSlotDX12 &fresh = props.pending;
	if ( props.verifying && stored && stored->ready && stored->epoch == epoch && !fresh.ineligible )
	{
		// 0 draw count or geometry (wrong LOD), 1 shader state, 2 model matrix, 3 vertex block. The pixel block is not
		// compared: it carries lighting and the eye, which depth coverage does not read.
		int difference = fresh.draws.size() != stored->draws.size() ? 0 : -1;
		char detail[256] = "";
		for ( size_t i = 0; difference < 0 && i < fresh.draws.size(); ++i )
		{
			const PropPrepassDrawDX12 &a = fresh.draws[i], &b = stored->draws[i];
			if ( a.mesh != b.mesh || a.indices != b.indices || a.firstIndex != b.firstIndex || a.indexCount != b.indexCount || a.primitive != b.primitive ||
				a.streams[0].buffer != b.streams[0].buffer || a.streams[1].buffer != b.streams[1].buffer || a.streams[1].byteOffset != b.streams[1].byteOffset )
				difference = 0;
			// Only the base texture: the other slots keep whatever an earlier material left there.
			else if ( a.snapshot != b.snapshot || a.vertexIndex != b.vertexIndex || a.pixelIndex != b.pixelIndex || a.material != b.material || a.cull != b.cull ||
				a.unusedFields != b.unusedFields || a.textures[0] != b.textures[0] )
			{
				difference = 1;
				int texture = 0;
				while ( texture < 15 && a.textures[texture] == b.textures[texture] ) ++texture;
				V_snprintf( detail, sizeof( detail ), " (draw %d: snapshot %d/%d vs %d/%d ps %d/%d material %d cull %d unused %d texture slot %d %d/%d)", int( i ),
					int( a.snapshot ), int( b.snapshot ), a.vertexIndex, b.vertexIndex, a.pixelIndex, b.pixelIndex, int( a.material != b.material ), int( a.cull != b.cull ),
					int( a.unusedFields != b.unusedFields ), texture, int( a.textures[texture] ), int( b.textures[texture] ) );
			}
			else if ( memcmp( &a.model, &b.model, sizeof( a.model ) ) )
				difference = 2;
			else if ( a.blocks[0].size != b.blocks[0].size || a.blocks[1].size != b.blocks[1].size )
				difference = 3;
			else
			{
				const unsigned char *x = fresh.bytes.data() + a.blocks[0].offset, *y = stored->bytes.data() + b.blocks[0].offset;
				for ( uint32 byte = 0; difference < 0 && byte < a.blocks[0].size; ++byte )
					if ( x[byte] != y[byte] && !( b.swayOffset >= 0 && byte >= uint32( b.swayOffset ) && byte < uint32( b.swayOffset ) + 16 ) )
						difference = 3;
			}
		}
		if ( difference >= 0 )
		{
			++m_DrawStats.prepassPropMismatches[difference];
			static unsigned reported = 0;
			if ( reported++ < 16 )
				Warning( "ShaderAPIDX12 prop prepass: slot %u (prop %u LOD %u) differs from the engine draw: %s%s\n", slotIndex, slotIndex >> 3, slotIndex & 7,
					difference == 0 ? "geometry" : difference == 1 ? "shader state" : difference == 2 ? "model matrix" : "vertex block", detail );
		}
	}
	fresh.epoch = epoch;
	fresh.stamp = PropPrepassStamp();
	fresh.ready = !fresh.ineligible;
	if ( !stored )
	{
		stored.reset( new PropPrepassSlotDX12 );
		++props.live;
	}
	*stored = std::move( fresh );
	fresh = {};
	props.status[slotIndex].store( stored->ineligible ? ( ( epoch + 1 ) | 0x80000000u ) : epoch + 1, std::memory_order_relaxed );
	++m_DrawStats.prepassPropCaptures;
}

void CShaderAPIDX12::ReplayPropPrepassDraw( PropPrepassSlotDX12 &slot, const PropPrepassDrawDX12 &draw )
{
	BeginPass( draw.snapshot );
	Bind( draw.material );
	SetVertexShaderIndex( draw.vertexIndex );
	SetPixelShaderIndex( draw.pixelIndex );
	for ( int sampler = 0; sampler < int( ARRAYSIZE( draw.textures ) ); ++sampler )
		BindTexture( Sampler_t( sampler ), draw.textures[sampler] );
	m_nUnusedVertexFields = draw.unusedFields;
	memcpy( m_UnusedTextureCoordinates, draw.unusedCoordinates, sizeof( m_UnusedTextureCoordinates ) );
	m_CullMode = draw.cull;
	m_ShadeMode = SHADER_SMOOTH;
	m_nBoneCount = 0;
	m_nMotionBoneRows = 1;
	if ( memcmp( &m_Matrices[MATERIAL_MODEL], &draw.model, sizeof( draw.model ) ) )
	{
		m_Matrices[MATERIAL_MODEL] = draw.model;
		m_bTransformsDirty = true;
	}
	if ( draw.swayOffset >= 0 && ( draw.swayTime || draw.swayWind ) )
	{
		float row[4];
		unsigned char *stored = slot.bytes.data() + draw.blocks[0].offset + draw.swayOffset;
		memcpy( row, stored, sizeof( row ) );
		if ( draw.swayTime )
			row[0] = m_RenderingFloats[FLOAT_RENDERPARM_L4D2_CURRENT_TIME];
		if ( draw.swayWind )
		{
			row[1] = m_RenderingVectors[VECTOR_RENDERPARM_WIND_DIRECTION].x;
			row[2] = m_RenderingVectors[VECTOR_RENDERPARM_WIND_DIRECTION].y;
		}
		memcpy( stored, row, sizeof( row ) );
	}
	for ( unsigned i = 0; i < 2; ++i )
	{
		const PropPrepassDrawDX12::Block &block = draw.blocks[i];
		// No model light rows: depth does not read them.
		const dx12native::NativeCBufferWriteDX12 write{ dx12native::kDX12NativeCBufferWriteMagic, dx12native::kDX12NativeCBufferVersion,
			i ? dx12native::kStagePixel : dx12native::kStageVertex, 1, i ? 1u : 2u, block.size, block.layoutHash, slot.bytes.data() + block.offset, block.legacyMap };
		ApplyNativeCBufferWrite( write, i != 0 );
	}
	VertexBindingDX12( &streams )[16] = m_DrawMeshBindings;
	streams[0] = draw.streams[0];
	streams[1] = draw.streams[1];
	streams[2] = {};
	DrawBuffers( streams, draw.indices, 0, draw.primitive, draw.firstIndex, draw.indexCount, true, draw.meshToken, draw.mesh );
}

//-----------------------------------------------------------------------------
// Purpose: Draws the captured prepass draws of the listed slots, then puts back the state the engine set
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ReplayPropPrepass( const uint32 *slots, uint32 count, uint32 epoch )
{
	PropPrepassDX12 &props = m_PropPrepass;
	if ( !count || !props.status || !m_pDevice )
		return;
	FlushBufferedPrimitives();
	const uint64 stamp = PropPrepassStamp();
	const VMatrix savedModel = m_Matrices[MATERIAL_MODEL];
	const int savedBones = m_nBoneCount, savedMotionRows = m_nMotionBoneRows, savedVertexIndex = m_nVertexShaderIndex, savedPixelIndex = m_nPixelShaderIndex;
	const MaterialCullMode_t savedCull = m_CullMode;
	const ShaderShadeMode_t savedShade = m_ShadeMode;
	const StateSnapshot_t savedSnapshot = m_hActiveSnapshotId;
	IMaterial *const savedMaterial = m_pBoundMaterial;
	const unsigned savedUnused = m_nUnusedVertexFields;
	bool savedCoordinates[ARRAYSIZE( m_UnusedTextureCoordinates )];
	memcpy( savedCoordinates, m_UnusedTextureCoordinates, sizeof( savedCoordinates ) );
	for ( uint32 i = 0; i < count; ++i )
	{
		PropPrepassSlotDX12 *stored = slots[i] < props.slots.size() ? props.slots[slots[i]].get() : nullptr;
		if ( stored && stored->ready && stored->epoch == epoch && stored->stamp != stamp )
		{
			stored->ready = false;
			props.status[slots[i]].store( 0, std::memory_order_relaxed );
		}
		if ( !stored || !stored->ready || stored->epoch != epoch )
		{
			// The client read a status this thread has since withdrawn: the prop has no prepass depth this frame.
			++m_DrawStats.prepassPropMisses;
			continue;
		}
		for ( const PropPrepassDrawDX12 &draw : stored->draws )
			ReplayPropPrepassDraw( *stored, draw );
		m_DrawStats.prepassPropReplays += stored->draws.size();
	}
	m_Matrices[MATERIAL_MODEL] = savedModel;
	m_bTransformsDirty = true;
	m_nBoneCount = savedBones;
	m_nMotionBoneRows = savedMotionRows;
	m_CullMode = savedCull;
	m_ShadeMode = savedShade;
	m_nUnusedVertexFields = savedUnused;
	memcpy( m_UnusedTextureCoordinates, savedCoordinates, sizeof( savedCoordinates ) );
	Bind( savedMaterial );
	if ( savedSnapshot >= 0 )
		BeginPass( savedSnapshot );
	SetVertexShaderIndex( savedVertexIndex );
	SetPixelShaderIndex( savedPixelIndex );
}
} // namespace shaderapidx12
