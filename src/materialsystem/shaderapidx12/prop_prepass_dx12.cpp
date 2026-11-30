//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Replay of static-prop draws (experimental): the main view's depth prepass (client cvar
//          r_dx12_prop_prepass_replay) and its colour pass (r_dx12_prop_color_replay).
//
//          Each of those passes submits every opaque prop through the engine: static-prop manager, model render,
//          studiorender, the material system and the PBR shader's dynamic state. A capture stores what that path left
//          in the shader API for one draw of a PBR model material (mesh streams, snapshot, shader indices, textures,
//          the two material blocks, the model matrix); replay restores it and calls DrawBuffers, which resolves the
//          pipeline and bindings exactly as it does for an engine draw.
//
//          Live inputs replay refreshes: tree sway (time and wind in vertex register 217) in both passes; in the colour
//          pass the eye position and the prop's model light rows. Props the engine lights itself are not captured.
//
//=============================================================================//

#include "shaderapi_dx12.h"
#include "shaderdevice_dx12.h"
#include "materialsystem/ishadersystem_declarations.h"
#include "renderparm.h"
#include "tier0/dbg.h"
#include "tier1/convar.h"
#include <algorithm>
#include <cstring>

static ConVar r_dx12_prop_replay_grouped( "r_dx12_prop_replay_grouped", "1", FCVAR_NONE, "Prop replay draws each pass of each material for all props before the next, instead of prop by prop as the engine submits them (fewer pipeline switches)." );
extern ConVar r_dx12_prop_autolod, r_dx12_prop_autolod_alphatest; // prop_lod_dx12.cpp
static ConVar r_dx12_prop_replay_fast( "r_dx12_prop_replay_fast", "1", FCVAR_NONE,
	"A replayed prop that follows another prop of the same pass and material reuses what the renderer resolved for that one (shaders, pipeline, targets, textures) and redoes only its own constants and geometry. 0: every replayed draw is resolved in full. 2: both, compared (-dx12stats prints the differences)." );
static ConVar r_dx12_prop_replay_instanced( "r_dx12_prop_replay_instanced", "1", FCVAR_NONE,
	"The depth prepass replay draws the props that share a mesh, a material and a level of detail in one instanced draw. 0: one draw per prop." );

namespace shaderapidx12
{
bool CShaderAPIDX12::SubmitPropRange( const CStudioPropRange &, const CStudioPropInstance *, int )
{
	AssertMsg( false, "Studio prop submission is not implemented" );
	return false;
}

namespace
{
// pbr_helper.cpp kModelEyePosRegister: the eye position pbr_model_ps51 rebuilds the world position from.
constexpr unsigned kModelEyeRegister = 56;
// pbr_helper.cpp kInfectedPixelRegister: nine rows only the INFECTED static variant reads. Only infected materials
// stage them, so a prop's pixel block holds whatever the last infected drawn left there.
constexpr unsigned kInfectedPixelRegister = 47, kInfectedPixelRows = 9;
// Draws below this many indices are not worth a generated level of detail.
constexpr int kMinPropLodIndices = 192;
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
	ClearPropLods(); // named by the captured draws dropped here
	if ( !props.live )
		return;
	for ( size_t i = 0; i < props.slots.size(); ++i )
		if ( props.slots[i] )
		{
			props.status[i].store( 0, std::memory_order_relaxed );
			props.slots[i].reset();
		}
	props.live = 0;
	memset( props.reasons, 0, sizeof( props.reasons ) );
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
	bool streamsFit = meshStreams && mesh && indices && !indexOffset && !indices->IsDynamic() &&
		streams[0].buffer && !streams[0].buffer->IsDynamic() && streams[0].repetitions == 1 && ( !streams[1].buffer || !streams[1].buffer->IsDynamic() );
	for ( unsigned i = 2; streamsFit && i < 16; ++i )
		streamsFit = !streams[i].buffer;
	const uint8 reason = !m_pBoundMaterial || m_hActiveSnapshotId < 0 || m_ActiveSnapshot.vertexShaderName != modelVS || m_ActiveSnapshot.pixelShaderName != modelPS ||
			!m_NativeVSBlocks[0].written || !m_NativePSBlocks[0].written ? 1 :
		m_pBoundMaterial->HasProxy() ? 2 : // a proxy may animate the alpha-tested texture or a vertex parameter
		m_nBoneCount != 0 || m_bMorphing || m_Deformations.Count() || m_hBoundGS != GEOMETRY_SHADER_HANDLE_INVALID ? 3 :
		!streamsFit ? 4 : 0;
	if ( reason )
	{
		if ( !slot.ineligible )
			slot.reason = reason;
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
	// What an instanced draw of several props shares: PBRMaterialVS as the capture verification reads it (the first 256
	// bytes without the hardware-morph rows), less the tree sway values replay refreshes each frame.
	draw.vertexBlockKey = dx12native::kFnvOffset;
	for ( uint32 byte = 0, sway = draw.swayOffset >= 0 ? uint32( draw.swayOffset ) : ~0u; byte < MIN( draw.blocks[0].size, 256u ); ++byte )
		if ( !( byte >= 128 && byte < 160 ) && !( byte >= sway && byte < sway + 4 && draw.swayTime ) && !( byte >= sway + 4 && byte < sway + 12 && draw.swayWind ) )
			draw.vertexBlockKey = dx12native::HashByte( draw.vertexBlockKey, slot.bytes[draw.blocks[0].offset + byte] );
	draw.relight = AdditiveRelightSnapshot();
	// Generated levels of detail: triangle lists of solid materials, alpha-tested ones (foliage cards) only on request.
	if ( r_dx12_prop_autolod.GetFloat() > 0.0f && primitive == MATERIAL_TRIANGLES && indexCount >= kMinPropLodIndices )
	{
		const bool alphaTested = m_pBoundMaterial->GetMaterialVarFlag( MATERIAL_VAR_ALPHATEST );
		if ( !alphaTested || r_dx12_prop_autolod_alphatest.GetBool() )
			draw.lod = FindPropLod( streams[0], *indices, firstIndex, indexCount, alphaTested );
	}
	if ( !m_PropPrepass.captureColour )
		return;
	// Colour pass: only a prop the engine gave neither lights nor an ambient cube (the client keeps props near dynamic
	// lights on the engine path), and only when the pixel block carries this view's eye where replay will refresh it.
	int lights[4];
	float eye[4] = {};
	draw.eyeOffset = LegacyFloatOffset( draw.blocks[1].legacyMap, kModelEyeRegister, draw.blocks[1].size );
	if ( draw.eyeOffset >= 0 )
		memcpy( eye, slot.bytes.data() + draw.blocks[1].offset + draw.eyeOffset, sizeof( eye ) );
	static const float noAmbient[6][4]{};
	const bool lit = SortLocalLights( lights ) != 0, ambient = memcmp( m_NativePSEngine.cAmbientCube, noAmbient, sizeof( noAmbient ) ) != 0;
	if ( lit || ambient || draw.eyeOffset < 0 || eye[0] != m_CameraPosition.x || eye[1] != m_CameraPosition.y || eye[2] != m_CameraPosition.z )
	{
		if ( !slot.ineligible )
			slot.reason = lit ? 5 : ambient ? 7 : 6;
		slot.ineligible = true;
		return;
	}
	draw.lightingOrigin = m_LightingOrigin;
	draw.rows = m_NativePSBlocks[0].rows != nullptr;
	draw.rowsOffset = m_NativePSBlocks[0].rowsOffset;
	draw.rowsMask = m_NativePSBlocks[0].rowsMask;
	draw.rowLimit = m_nStagedRowsLimit;
}

//-----------------------------------------------------------------------------
// Purpose: Opens or closes a capture bracket around one prop's engine draw in the slot's pass. Closing publishes the
//          slot; with verify it first compares the fresh capture with the stored one.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ReplayPropPrepassCapture( uint32 slotIndex, uint32 epoch, bool begin, bool verify )
{
	PropPrepassDX12 &props = m_PropPrepass;
	FlushBufferedPrimitives();
	if ( begin )
	{
		props.pending = {};
		// Outside the slot's pass nothing is captured, and an empty capture must not read as "this prop draws nothing".
		props.captureColour = ( slotIndex & 1 ) != 0;
		props.capturing = props.status && slotIndex < kPrepassPropSlots && ( props.captureColour ?
			!m_bDepthPrepass && !MotionPassActive() && !m_ScreenSpace.contactReplay && !m_pDevice->Lighting().ShadowPassActive() : m_bDepthPrepass );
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
		// 0 draw count or geometry (wrong LOD), 1 shader state, 2 model matrix, 3 constants. A depth slot's pixel block is
		// not compared: it carries lighting and the eye, which depth coverage does not read.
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
				// PBRMaterialVS: transforms, morph, vertex colour and tree sway fill the first 256 bytes. The morph rows
				// (bytes 128-159) hold the engine's hardware-morph state, which only the MORPHING variant reads and a
				// captured draw never uses. The infected wound rows after byte 256 are staged only by infected materials;
				// a prop's block keeps whatever the last one left.
				const unsigned char *x = fresh.bytes.data() + a.blocks[0].offset, *y = stored->bytes.data() + b.blocks[0].offset;
				for ( uint32 byte = 0; difference < 0 && byte < MIN( a.blocks[0].size, 256u ); ++byte )
					if ( x[byte] != y[byte] && !( byte >= 128 && byte < 160 ) && !( b.swayOffset >= 0 && byte >= uint32( b.swayOffset ) && byte < uint32( b.swayOffset ) + 16 ) )
					{
						difference = 3;
						V_snprintf( detail, sizeof( detail ), " (draw %d: byte %u of %u, snapshot %d, vs %d)", int( i ), byte, a.blocks[0].size, int( a.snapshot ), a.vertexIndex );
					}
			}
			// Colour: the pixel block outside the eye row and the model light rows (replay rewrites both) and the
			// infected rows (never read by a prop's variant), and the engine's lighting inputs for the prop.
			if ( difference < 0 && ( slotIndex & 1 ) )
			{
				const unsigned char *x = fresh.bytes.data() + a.blocks[1].offset, *y = stored->bytes.data() + b.blocks[1].offset;
				const uint32 eye = uint32( b.eyeOffset ), rows = b.rows ? b.rowsOffset : ~0u;
				uint32 infected[kInfectedPixelRows];
				for ( unsigned row = 0; row < kInfectedPixelRows; ++row )
					infected[row] = uint32( LegacyFloatOffset( b.blocks[1].legacyMap, kInfectedPixelRegister + row, b.blocks[1].size ) );
				const auto unread = [&]( uint32 byte )
				{
					for ( uint32 offset : infected )
						if ( byte >= offset && byte < offset + 16 )
							return true;
					return false;
				};
				for ( uint32 byte = 0; difference < 0 && byte < a.blocks[1].size; ++byte )
					if ( x[byte] != y[byte] && !( byte >= eye && byte < eye + 16 ) && !( byte >= rows && byte < rows + 112 ) && !unread( byte ) )
					{
						difference = 3;
						V_snprintf( detail, sizeof( detail ), " (draw %d: pixel block byte %u of %u, snapshot %d, ps %d)", int( i ), byte, a.blocks[1].size, int( a.snapshot ), a.pixelIndex );
					}
				const bool origin = a.lightingOrigin != b.lightingOrigin;
				if ( difference < 0 && ( origin || a.eyeOffset != b.eyeOffset || a.rows != b.rows || a.rowsOffset != b.rowsOffset || a.rowsMask != b.rowsMask || a.rowLimit != b.rowLimit ) )
				{
					difference = 3;
					V_snprintf( detail, sizeof( detail ), " (draw %d: lighting inputs, rows %d/%d limit %d/%d, origin %.0f %.0f %.0f vs %.0f %.0f %.0f, prop at %.0f %.0f %.0f)",
						int( i ), int( a.rows ), int( b.rows ), a.rowLimit, b.rowLimit, a.lightingOrigin.x, a.lightingOrigin.y, a.lightingOrigin.z,
						b.lightingOrigin.x, b.lightingOrigin.y, b.lightingOrigin.z, a.model[0][3], a.model[1][3], a.model[2][3] );
				}
			}
		}
		if ( difference >= 0 )
		{
			++m_DrawStats.prepassPropMismatches[difference];
			static unsigned reported = 0;
			if ( reported++ < 16 )
				Warning( "ShaderAPIDX12 prop prepass: slot %u (prop %u LOD %u %s) differs from the engine draw: %s%s\n", slotIndex, slotIndex >> 4, ( slotIndex >> 1 ) & 7,
					slotIndex & 1 ? "colour" : "depth", difference == 0 ? "geometry" : difference == 1 ? "shader state" : difference == 2 ? "model matrix" : "constants", detail );
		}
	}
	++m_DrawStats.prepassPropCaptures;
	if ( fresh.ineligible && stored && stored->ready && stored->epoch == epoch )
	{
		// The prop stopped being replayable (engine lights reached it, a decal draw joined it). With queued rendering
		// the client read this slot's status a frame ago, and replays of the stored capture may already follow in the
		// queue: it stays drawable for those, and only the status sends the prop back through the engine from now on.
		--props.reasons[stored->reason];
		stored->reason = fresh.reason;
		++props.reasons[stored->reason];
		fresh = {};
		props.status[slotIndex].store( ( epoch + 1 ) | 0x80000000u, std::memory_order_relaxed );
		return;
	}
	fresh.epoch = epoch;
	fresh.stamp = PropPrepassStamp();
	fresh.ready = !fresh.ineligible;
	if ( stored )
		--props.reasons[stored->reason];
	else
	{
		stored.reset( new PropPrepassSlotDX12 );
		++props.live;
	}
	*stored = std::move( fresh );
	++props.reasons[stored->reason];
	fresh = {};
	props.status[slotIndex].store( stored->ineligible ? ( ( epoch + 1 ) | 0x80000000u ) : epoch + 1, std::memory_order_relaxed );
}

// sameState: the replayed draw before this one left this draw's pass, material, shader indices and textures bound.
void CShaderAPIDX12::ReplayPropPrepassDraw( PropPrepassSlotDX12 &slot, const PropPrepassDrawDX12 &draw, int level, bool sameState, bool verifyRun )
{
	if ( !sameState )
	{
		BeginPass( draw.snapshot );
		Bind( draw.material );
		// An instanced draw runs the variant that takes each prop's model rows from m_PropInstances.transforms.
		SetVertexShaderIndex( draw.vertexIndex | ( m_PropInstances.instances ? dx12native::kPbrModelVsInstanced : 0 ) );
		SetPixelShaderIndex( draw.pixelIndex );
		m_nUnusedVertexFields = draw.unusedFields;
		memcpy( m_UnusedTextureCoordinates, draw.unusedCoordinates, sizeof( m_UnusedTextureCoordinates ) );
		m_CullMode = draw.cull;
		m_ShadeMode = SHADER_SMOOTH;
		m_nBoneCount = 0;
		m_nMotionBoneRows = 1;
	}
	// Always: the slots a material does not sample hold whatever was bound when the prop was captured, so two props
	// of one material differ there. ReplayRunDraw compares the sampled ones.
	for ( int sampler = 0; sampler < int( ARRAYSIZE( draw.textures ) ); ++sampler )
		BindTexture( Sampler_t( sampler ), draw.textures[sampler] );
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
	const bool colour = draw.eyeOffset >= 0;
	if ( colour )
	{
		m_LightingOrigin = draw.lightingOrigin;
		static const float none[6][4]{};
		if ( memcmp( m_NativePSEngine.cAmbientCube, none, sizeof( none ) ) || memcmp( m_NativePSEngine.cLightInfo, none, sizeof( none ) ) )
		{
			memset( m_NativePSEngine.cAmbientCube, 0, sizeof( m_NativePSEngine.cAmbientCube ) );
			memset( m_NativePSEngine.cLightInfo, 0, sizeof( m_NativePSEngine.cLightInfo ) );
			++m_nNativePSEngineVersion;
		}
		const float eye[4] = { m_CameraPosition.x, m_CameraPosition.y, m_CameraPosition.z, 1.f };
		memcpy( slot.bytes.data() + draw.blocks[1].offset + draw.eyeOffset, eye, 3 * sizeof( float ) );
	}
	for ( unsigned i = 0; i < 2; ++i )
	{
		const PropPrepassDrawDX12::Block &block = draw.blocks[i];
		dx12native::NativeCBufferWriteDX12 write{ dx12native::kDX12NativeCBufferWriteMagic, dx12native::kDX12NativeCBufferVersion,
			i ? dx12native::kStagePixel : dx12native::kStageVertex, 1, i ? 1u : 2u, block.size, block.layoutHash, slot.bytes.data() + block.offset, block.legacyMap };
		// Depth does not read the model light rows; colour takes the rows staged for this prop by ReplayPropPrepass.
		if ( i && colour && draw.rows )
		{
			write.modelRowsOffsetPlusOne = draw.rowsOffset + 1;
			write.modelRowsMask = draw.rowsMask;
		}
		ApplyNativeCBufferWrite( write, i != 0 );
	}
	VertexBindingDX12( &streams )[16] = m_DrawMeshBindings;
	streams[0] = draw.streams[0];
	streams[1] = draw.streams[1];
	streams[2] = {};
	CIndexBufferDX12 *indices = draw.indices;
	int firstIndex = draw.firstIndex, indexCount = draw.indexCount;
	if ( level >= 0 )
	{
		const PropLodDX12::Level &lod = draw.lod->levels[level];
		indices = draw.lod->indices.get();
		firstIndex = lod.firstIndex;
		indexCount = lod.indexCount;
		const uint64 copies = MAX( m_PropInstances.instances, 1u );
		m_DrawStats.prepassPropLodDraws += copies;
		m_DrawStats.prepassPropLodTriangles[0] += copies * ( draw.indexCount / 3 );
		m_DrawStats.prepassPropLodTriangles[1] += copies * ( indexCount / 3 );
	}
	// With verifyRun the continuation only prepares its bindings; DrawBuffers then draws and compares them with its own.
	if ( !sameState || !ReplayRunDraw( streams, indices, firstIndex, indexCount, draw.meshToken, draw.mesh, !verifyRun ) )
		DrawBuffers( streams, indices, 0, draw.primitive, firstIndex, indexCount, true, draw.meshToken, draw.mesh );
}

//-----------------------------------------------------------------------------
// Purpose: Depth prepass: draws `count` props that differ only in their model matrix as one instanced draw of the
//          first one. False when the shader pack has no instanced variant of its vertex shader or the rows cannot be
//          uploaded: the caller draws them one by one.
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::ReplayPropPrepassInstanced( const PropPrepassDX12::Item *items, size_t count )
{
	const PropPrepassDrawDX12 &draw = *items[0].draw;
	if ( draw.snapshot < 0 || draw.snapshot >= static_cast<StateSnapshot_t>( m_Snapshots.Count() ) )
		return false;
	const ShaderRecordDX12 *record = ResolveNamedShader( "pbr_model_vs51", false, m_Snapshots[draw.snapshot].staticVertexIndex, draw.vertexIndex | dx12native::kPbrModelVsInstanced );
	if ( !record || !record->legacyBytecode.IsEmpty() )
		return false;
	// The three rows the vertex shader reads as cModel[0], per prop.
	std::vector<float> &rows = m_PropPrepass.instanceRows;
	rows.resize( count * 12 );
	for ( size_t i = 0; i < count; ++i )
		memcpy( &rows[i * 12], items[i].draw->model.Base(), 12 * sizeof( float ) );
	const size_t bytes = rows.size() * sizeof( float );
	D3D12_GPU_VIRTUAL_ADDRESS address = 0;
	if ( !m_Pipeline.UploadTransient( rows.data(), bytes, bytes, D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT, m_pDevice->NextFenceValue(), address ) )
		return false;
	m_PropInstances.instances = static_cast<UINT>( count );
	m_PropInstances.transforms = address;
	ReplayPropPrepassDraw( *items[0].slot, draw, items[0].level, false, false );
	m_PropInstances = {};
	++m_DrawStats.prepassPropInstancedDraws;
	m_DrawStats.prepassPropInstances += count;
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Draws the captured draws of the listed slots (one pass per list), then puts back the state the engine set
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ReplayPropPrepass( const DX12PropReplaySlot *slots, uint32 count )
{
	PropPrepassDX12 &props = m_PropPrepass;
	if ( !count || !props.status || !m_pDevice )
		return;
	FlushBufferedPrimitives();
	PublishPropLods();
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
	// Colour: captured props have no engine lights.
	const bool colour = ( slots[0].slot & 1 ) != 0;
	const Vector savedLightingOrigin = m_LightingOrigin;
	LightDesc_t savedLights[ARRAYSIZE( m_Lights )];
	if ( colour )
	{
		for ( size_t i = 0; i < ARRAYSIZE( m_Lights ); ++i )
		{
			savedLights[i] = m_Lights[i];
			m_Lights[i].m_Type = MATERIAL_LIGHT_DISABLE;
		}
		m_bLightingDirty = true;
	}
	// The engine submits prop by prop, so a two-pass material alternates its pipelines draw after draw.
	std::vector<std::pair<PropPrepassSlotDX12 *, float>> &order = props.order;
	order.clear();
	for ( uint32 i = 0; i < count; ++i )
	{
		const uint32 index = slots[i].slot;
		PropPrepassSlotDX12 *stored = index < props.slots.size() ? props.slots[index].get() : nullptr;
		if ( stored && stored->ready && stored->stamp != stamp )
		{
			stored->ready = false;
			props.status[index].store( 0, std::memory_order_relaxed );
		}
		// The capture's epoch is not compared: one made under another epoch since the client chose this slot (the prop
		// crossed the lighting split distance, the fog mode changed, a decal landed) is still a valid draw of the prop.
		if ( !stored || !stored->ready )
		{
			// The client read a status this thread has since withdrawn: the prop is not drawn in this pass this frame.
			++m_DrawStats.prepassPropMisses;
			continue;
		}
		if ( !stored->draws.empty() )
			order.emplace_back( stored, slots[i].pixelsPerUnit );
	}
	// A generated level of detail is used when its error stays under r_dx12_prop_autolod pixels at the prop.
	const float allowedError = r_dx12_prop_autolod.GetFloat();
	std::vector<PropPrepassDX12::Item> &items = props.items;
	items.clear();
	for ( const std::pair<PropPrepassSlotDX12 *, float> &listed : order )
	{
		PropPrepassSlotDX12 *stored = listed.first;
		for ( const PropPrepassDrawDX12 &draw : stored->draws )
		{
			// The same request the shader makes: this frame's light rows for the prop's lighting origin.
			if ( draw.rows && !stored->stagedRows )
			{
				m_LightingOrigin = draw.lightingOrigin;
				m_pDevice->Lighting().CaptureModelRows( draw.rowLimit, stored->stagedRows );
			}
			int level = -1;
			if ( draw.lod && draw.lod->ready && allowedError > 0.0f && listed.second > 0.0f )
				for ( int i = draw.lod->levelCount - 1; i >= 0 && level < 0; --i )
					if ( draw.lod->levels[i].error * listed.second <= allowedError )
						level = i;
			items.push_back( { stored, &draw, level } );
		}
		m_DrawStats.prepassPropReplays += stored->draws.size();
	}
	// One pass of one material for all props, then the next: the additive relight passes last, each over the pass its
	// prop already drew. Within a material, props of one mesh draw back to back and only the prop's own state changes.
	const bool grouped = r_dx12_prop_replay_grouped.GetBool();
	std::sort( items.begin(), items.end(), [grouped]( const PropPrepassDX12::Item &a, const PropPrepassDX12::Item &b )
	{
		const PropPrepassDrawDX12 &x = *a.draw, &y = *b.draw;
		if ( !grouped )
			return a.slot->draws[0].mesh != b.slot->draws[0].mesh ? a.slot->draws[0].mesh < b.slot->draws[0].mesh : a.slot != b.slot ? a.slot < b.slot : a.draw < b.draw;
		return x.relight != y.relight ? y.relight : x.snapshot != y.snapshot ? x.snapshot < y.snapshot : x.material != y.material ? x.material < y.material :
			x.mesh != y.mesh ? x.mesh < y.mesh : a.level != b.level ? a.level < b.level : x.vertexBlockKey != y.vertexBlockKey ? x.vertexBlockKey < y.vertexBlockKey : a.draw < b.draw;
	} );
	const int fast = r_dx12_prop_replay_fast.GetInt();
	// Whether two captured draws differ in nothing DrawBuffers resolves per pass and material: only in the prop (and
	// possibly in their textures, which ReplayRunDraw compares where the shaders sample them).
	const auto sameState = []( const PropPrepassDrawDX12 &a, const PropPrepassDrawDX12 &b )
	{
		return a.snapshot == b.snapshot && a.material == b.material && a.vertexIndex == b.vertexIndex && a.pixelIndex == b.pixelIndex && a.primitive == b.primitive &&
			a.cull == b.cull && a.unusedFields == b.unusedFields && !memcmp( a.unusedCoordinates, b.unusedCoordinates, sizeof( a.unusedCoordinates ) ) &&
			a.streams[0].format == b.streams[0].format &&
			!a.streams[1].buffer == !b.streams[1].buffer && a.streams[1].format == b.streams[1].format &&
			a.blocks[0].legacyMap == b.blocks[0].legacyMap && a.blocks[0].layoutHash == b.blocks[0].layoutHash && a.blocks[0].size == b.blocks[0].size &&
			a.blocks[1].legacyMap == b.blocks[1].legacyMap && a.blocks[1].layoutHash == b.blocks[1].layoutHash && a.blocks[1].size == b.blocks[1].size;
	};
	// Depth only: whether two props can be instances of one draw, i.e. differ in nothing but the model matrix and, in
	// what the depth pass does not read, their vertex colours and pixel constants (see ReplayPropPrepassCapture).
	const bool instancing = !colour && grouped && r_dx12_prop_replay_instanced.GetBool();
	const auto sameInstance = [&sameState]( const PropPrepassDX12::Item &x, const PropPrepassDX12::Item &y )
	{
		const PropPrepassDrawDX12 &a = *x.draw, &b = *y.draw;
		return x.level == y.level && a.lod == b.lod && a.mesh == b.mesh && a.meshToken == b.meshToken && a.indices == b.indices && a.firstIndex == b.firstIndex &&
			a.indexCount == b.indexCount && a.streams[0].buffer == b.streams[0].buffer && a.streams[0].byteOffset == b.streams[0].byteOffset &&
			a.streams[0].firstVertex == b.streams[0].firstVertex && a.streams[0].vertexCount == b.streams[0].vertexCount &&
			a.vertexBlockKey == b.vertexBlockKey && a.swayOffset == b.swayOffset && a.swayTime == b.swayTime && a.swayWind == b.swayWind && a.textures[0] == b.textures[0] && sameState( a, b );
	};
	// The instanced draws first, then the props drawn one by one: mixed, the two variants of a material's vertex
	// shader would alternate and switch pipeline each time.
	if ( instancing )
		for ( size_t i = 0; i < items.size(); )
		{
			size_t end = i + 1;
			// COMPRESSED_VERTS + 2 * SKINNING + 4 * MORPHING: the instanced variant is rigid.
			if ( !( items[i].draw->vertexIndex & 6 ) )
				while ( end < items.size() && sameInstance( items[i], items[end] ) )
					++end;
			if ( end - i > 1 && ReplayPropPrepassInstanced( &items[i], end - i ) )
				for ( size_t drawn = i; drawn < end; ++drawn )
					items[drawn].draw = nullptr;
			i = end;
		}
	const PropPrepassDrawDX12 *previous = nullptr;
	m_ReplayRun.valid = false;
	m_ReplayRun.recording = fast != 0;
	for ( const PropPrepassDX12::Item &item : items )
	{
		if ( !item.draw )
			continue; // drawn above
		if ( item.draw->rows )
			m_StagedRows = item.slot->stagedRows;
		ReplayPropPrepassDraw( *item.slot, *item.draw, item.level, previous && m_ReplayRun.valid && sameState( *previous, *item.draw ), fast == 2 );
		previous = item.draw;
	}
	m_ReplayRun.recording = m_ReplayRun.valid = m_ReplayRun.verifyPending = false;
	for ( const std::pair<PropPrepassSlotDX12 *, float> &listed : order )
		listed.first->stagedRows.reset();
	if ( colour )
	{
		for ( size_t i = 0; i < ARRAYSIZE( m_Lights ); ++i )
			m_Lights[i] = savedLights[i];
		m_bLightingDirty = true;
		m_LightingOrigin = savedLightingOrigin;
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
