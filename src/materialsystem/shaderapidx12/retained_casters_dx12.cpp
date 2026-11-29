//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Retained shadow casters. A moving studio model drawn into a shadow chart normally goes through the engine's
//          model path (studiorender, the material system, the DepthWrite shader) once per chart. The client lists the
//          strips that path would draw (IShaderAPIDX12Lighting::RegisterRetainedCaster, as R_StudioDrawGroupHWSkin
//          draws them under the depth-write override) and sends only the model's pose-to-world bones per draw
//          (DrawRetainedCaster). The strips go straight into the open shadow caster batch: rigid or skinned instanced
//          depth draws, alpha-tested ones with their base texture.
//
//          What the material system would have set for the four depth-write variants (studiorender's
//          __DepthWrite<alpha><nocull><treesway> with tree sway 0; ropes' __DepthWrite<alpha><nocull>): snapshot, pixel
//          shader index, the pixel block holding the alpha threshold. It is learned from engine draws of those materials
//          (LearnDepthWriteTemplate). Lists name static meshes; every DestroyStaticMesh drops them.
//
//=============================================================================//

#include "shaderapi_dx12.h"
#include "shaderdevice_dx12.h"
#include "materialsystem/imaterial.h"
#include "tier0/dbg.h"
#include <cstring>

namespace shaderapidx12
{
namespace
{
// The bytes inside a native block that legacy float register c0 component x lands in (depthwrite_ps51's scalar
// g_AlphaThreshold), or false when the layout has no such float.
bool ThresholdBytes( const dx12native::NativeCBufferLegacyMapDX12 *map, uint32 byteSize, int &offset, int &bytes )
{
	for ( uint32 i = 0; map && i < map->entryCount; ++i )
	{
		const dx12native::NativeCBufferLegacyEntryDX12 &entry = map->entries[i];
		if ( entry.bank != dx12native::kLegacyFloat || entry.reg != 0 || entry.component || entry.elementCount != 1 ||
			!entry.elementBytes || entry.elementBytes > 16 || entry.elementBytes % 4 || entry.byteOffset + entry.elementBytes > byteSize )
			continue;
		offset = int( entry.byteOffset );
		bytes = entry.elementBytes;
		return true;
	}
	return false;
}
} // namespace

//-----------------------------------------------------------------------------
// Purpose: Any thread. The lists name meshes that may be gone; the recording owner drops them at its next use.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::DropRetainedCasters()
{
	uint32 next = m_Retained.published.load( std::memory_order_relaxed ) + 1;
	if ( !next ) next = 1;
	m_Retained.published.store( next, std::memory_order_release );
}

void CShaderAPIDX12::SyncRetainedGeneration()
{
	RetainedCastersDX12 &retained = m_Retained;
	const uint32 published = retained.published.load( std::memory_order_acquire );
	if ( retained.generation == published )
		return;
	FOR_EACH_HASHTABLE( retained.lists, i )
		delete retained.lists[i];
	retained.lists.RemoveAll();
	retained.generation = published;
}

//-----------------------------------------------------------------------------
// Purpose: DrawBuffers, shadow pass. The bound material is one of studiorender's depth-write overrides: keep what the
//          material system set for it.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::LearnDepthWriteTemplate()
{
	RetainedCastersDX12 &retained = m_Retained;
	IMaterial *material = m_pBoundMaterial;
	if ( !material || m_hActiveSnapshotId < 0 )
		return;
	int variant = -2;
	for ( int i = 0; i < retained.knownCount; ++i )
		if ( retained.known[i].material == material )
			variant = retained.known[i].variant;
	if ( variant == -2 )
	{
		if ( material == retained.lastRejected )
			return;
		const char *name = material->GetName();
		const auto bit = [&]( int i ) { return name[i] == '0' || name[i] == '1'; };
		if ( !name || V_strnicmp( name, "__DepthWrite", 12 ) || !bit( 12 ) || !bit( 13 ) || ( name[14] && ( !bit( 14 ) || name[15] ) ) ||
			retained.knownCount == ARRAYSIZE( retained.known ) )
		{
			retained.lastRejected = material;
			return;
		}
		// A tree-sway variant moves vertices in its vertex shader: never a template.
		variant = name[14] == '1' ? -1 : ( name[12] - '0' ) * 2 + ( name[13] - '0' );
		retained.known[retained.knownCount].material = material;
		retained.known[retained.knownCount++].variant = variant;
	}
	if ( variant < 0 )
		return;
	DepthWriteTemplateDX12 &learned = retained.templates[variant];
	const uint32 bit = 1u << variant;
	const bool alphaTest = ( variant & 2 ) != 0;
	if ( ( retained.templateBits.load( std::memory_order_relaxed ) & bit ) && learned.snapshot == m_hActiveSnapshotId && learned.pixelIndex == m_nPixelShaderIndex )
		return;
	// An alpha-tested variant only counts with its pixel block (the threshold register is patched per strip).
	const NativeCBufferSlotDX12 &block = m_NativePSBlocks[0];
	if ( alphaTest && ( !m_ActiveSnapshot.alphaTest || !block.written || !block.byteSize ) )
		return;
	learned.snapshot = m_hActiveSnapshotId;
	learned.pixelIndex = m_nPixelShaderIndex;
	if ( alphaTest )
	{
		learned.psBlock.CopyArray( block.bytes.Base(), int( block.byteSize ) );
		learned.legacyMap = block.legacyMap;
		learned.layoutHash = block.layoutHash;
		if ( !ThresholdBytes( block.legacyMap, block.byteSize, learned.alphaOffset, learned.alphaBytes ) )
			return;
	}
	retained.templateBits.fetch_or( bit, std::memory_order_release );
}

//-----------------------------------------------------------------------------
// Purpose: Queued registration (RetainedRegister packet). draws[i].texture carries a 1-based index into textures.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::RegisterRetainedCaster( uint32 id, uint32 generation, uint32 boneCount, const CUtlVector<DX12RetainedCasterDraw> &draws,
	const CUtlVector<int16> &bones, const std::vector<std::string> &textures )
{
	COMPILE_TIME_ASSERT( DX12_RETAINED_CASTER_PALETTE_BONES == kCasterPaletteBones );
	RetainedCastersDX12 &retained = m_Retained;
	SyncRetainedGeneration();
	if ( generation != retained.generation || !id )
		return;
	RetainedCasterListDX12 *list = new RetainedCasterListDX12;
	list->boneCount = boneCount;
	list->bones.CopyArray( bones.Base(), bones.Count() );
	for ( const std::string &name : textures )
	{
		list->textureNames.AddToTail( CUtlString( name.c_str() ) );
		list->textures.AddToTail( INVALID_SHADERAPI_TEXTURE_HANDLE );
		list->textureScans.AddToTail( -1 );
	}
	bool valid = boneCount > 0;
	for ( int i = 0; valid && i < draws.Count(); ++i )
	{
		const DX12RetainedCasterDraw &in = draws[i];
		CMeshDX12 *mesh = in.meshToken ? static_cast<CMeshDX12 *>( reinterpret_cast<IMesh *>( in.meshToken ) ) : nullptr;
		const uintptr_t texture = reinterpret_cast<uintptr_t>( in.texture );
		valid = mesh && !mesh->IsDynamic() && in.firstIndex >= 0 && in.indexCount > 0 && in.indexCount % 3 == 0 &&
			in.firstIndex <= mesh->DrawIndices().WrittenCount() && in.indexCount <= mesh->DrawIndices().WrittenCount() - in.firstIndex &&
			mesh->DrawVertices().WrittenCount() > 0 && in.boneCount > 0 && in.boneFirst <= uint32( bones.Count() ) &&
			in.boneCount <= uint32( bones.Count() ) - in.boneFirst && in.boneCount <= kCasterPaletteBones &&
			( !( in.flags & DX12_RETAINED_CASTER_ALPHATEST ) || ( texture >= 1 && texture <= textures.size() ) );
		for ( uint32 b = 0; valid && b < in.boneCount; ++b )
			valid = bones[in.boneFirst + b] < int( boneCount );
		if ( !valid )
			break;
		RetainedCasterDrawDX12 &draw = list->draws[list->draws.AddToTail()];
		draw.mesh = mesh;
		draw.meshToken = in.meshToken;
		draw.firstIndex = in.firstIndex;
		draw.indexCount = in.indexCount;
		draw.boneFirst = in.boneFirst;
		draw.boneCount = in.boneCount;
		draw.flags = in.flags;
		draw.alphaRef = in.alphaRef;
		draw.texture = ( in.flags & DX12_RETAINED_CASTER_ALPHATEST ) ? int( texture - 1 ) : -1;
	}
	if ( !valid )
	{
		static unsigned reported = 0;
		if ( reported++ < 8 )
			Warning( "ShaderAPIDX12: retained shadow caster %u rejected (a strip names no static mesh range or bone)\n", id );
		delete list;
		return;
	}
	const UtlHashHandle_t existing = retained.lists.Find( id );
	if ( existing != retained.lists.InvalidHandle() )
	{
		delete retained.lists[existing];
		retained.lists[existing] = list;
	}
	else
		retained.lists.Insert( id, list );
}

//-----------------------------------------------------------------------------
// Purpose: The handle of an alpha-tested strip's base texture, looked up by name once and again when it is gone.
//-----------------------------------------------------------------------------
ShaderAPITextureHandle_t CShaderAPIDX12::RetainedTexture( RetainedCasterListDX12 &list, int index )
{
	ShaderAPITextureHandle_t &handle = list.textures[index];
	if ( handle != INVALID_SHADERAPI_TEXTURE_HANDLE && FindTexture( handle ) )
		return handle;
	handle = INVALID_SHADERAPI_TEXTURE_HANDLE;
	// A name no texture has is looked up again only once textures were created or destroyed since.
	int &scanned = list.textureScans[index];
	if ( scanned == int( m_Textures.Count() ) )
		return handle;
	const char *name = list.textureNames[index].Get();
	FOR_EACH_HASHTABLE( m_Textures, entry )
		if ( !V_stricmp( m_Textures[entry]->name.Get(), name ) )
		{
			handle = m_Textures.Key( entry );
			break;
		}
	scanned = handle == INVALID_SHADERAPI_TEXTURE_HANDLE ? int( m_Textures.Count() ) : -1;
	return handle;
}

//-----------------------------------------------------------------------------
// Purpose: Queued (RetainedDraw packet, or a tagged replay). Adds every strip of the list to the open caster batch,
//          its palette built from poseToWorld through the strip's slot -> bone map.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::DrawRetainedCaster( uint32 id, const float *poseToWorld, uint32 boneCount )
{
	RetainedCastersDX12 &retained = m_Retained;
	SyncRetainedGeneration();
	const UtlHashHandle_t handle = retained.lists.Find( id );
	RetainedCasterListDX12 *list = handle != retained.lists.InvalidHandle() ? retained.lists[handle] : nullptr;
	TaggedCasterStateDX12 &tagged = m_TaggedCasters;
	if ( !list || list->boneCount != boneCount || !m_CasterBatch.active || !poseToWorld )
	{
		// Nothing recorded: later charts of this frame must not take the caster as complete.
		if ( tagged.active )
			tagged.current.complete = false;
		++retained.misses;
		return;
	}
	if ( tagged.active )
	{
		TaggedCasterDrawDX12 &record = tagged.draws[tagged.draws.AddToTail()];
		memset( &record, 0, sizeof( record ) );
		record.retainedList = id;
		record.rowFirst = static_cast<uint32>( tagged.rows.Count() );
		record.rowFloats = boneCount * 12;
		tagged.rows.AddMultipleToTail( int( boneCount * 12 ), poseToWorld );
		++tagged.current.count;
	}
	const uint32 templates = retained.templateBits.load( std::memory_order_relaxed );
	if ( retained.palette.Count() < int( kCasterPaletteFloats ) )
		retained.palette.SetCount( kCasterPaletteFloats );
	float *palette = retained.palette.Base();
	for ( const RetainedCasterDrawDX12 &draw : list->draws )
	{
		const bool alphaTest = ( draw.flags & DX12_RETAINED_CASTER_ALPHATEST ) != 0;
		const int variant = ( alphaTest ? 2 : 0 ) + ( ( draw.flags & DX12_RETAINED_CASTER_NOCULL ) ? 1 : 0 );
		const DepthWriteTemplateDX12 &learned = retained.templates[variant];
		if ( !( templates & ( 1u << variant ) ) || learned.snapshot < 0 || learned.snapshot >= static_cast<StateSnapshot_t>( m_Snapshots.Count() ) )
		{
			++retained.misses;
			continue;
		}
		CasterAlphaDX12 alpha;
		if ( alphaTest )
		{
			alpha.alphaTemplate = variant;
			alpha.texture = RetainedTexture( *list, draw.texture );
			alpha.alphaRef = draw.alphaRef;
			if ( alpha.texture == INVALID_SHADERAPI_TEXTURE_HANDLE )
			{
				++retained.misses;
				continue;
			}
		}
		const bool skinned = ( draw.flags & DX12_RETAINED_CASTER_SKINNED ) != 0;
		for ( uint32 slot = 0; slot < draw.boneCount; ++slot )
		{
			const int bone = MAX( int( list->bones[draw.boneFirst + slot] ), 0 );
			memcpy( palette + slot * 12, poseToWorld + bone * 12, 12 * sizeof( float ) );
		}
		CMeshDX12 &mesh = *draw.mesh;
		const VertexBindingDX12 stream0 = { &mesh.DrawVertices(), 0, 0, static_cast<uint32_t>( mesh.DrawVertices().WrittenCount() ), 1, mesh.GetVertexFormat() };
		const int vsDynamicIndex = ( CompressionType( mesh.GetVertexFormat() ) == VERTEX_COMPRESSION_ON ? 1 : 0 ) + ( skinned ? 2 : 0 );
		AddShadowCasterInstance( draw.meshToken, &mesh, stream0, &mesh.DrawIndices(), draw.firstIndex, draw.indexCount, learned.snapshot,
			vsDynamicIndex, palette, int( ( skinned ? draw.boneCount : 1 ) * 12 ), alpha );
		++retained.drawn;
		retained.triangles += uint32( draw.indexCount ) / 3;
	}
}

//-----------------------------------------------------------------------------
// Purpose: FlushShadowCasterBatch, before an alpha-tested group's DrawBuffers: the pixel shader index, base texture
//          and pixel block (threshold patched) the DepthWrite shader would have set. False when they are gone.
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::ApplyRetainedAlphaState( const CasterGroupDX12 &group )
{
	const DepthWriteTemplateDX12 &learned = m_Retained.templates[group.alphaTemplate];
	if ( learned.alphaOffset < 0 || !learned.psBlock.Count() || !FindTexture( group.alphaTexture ) )
		return false;
	m_nPixelShaderIndex = learned.pixelIndex;
	m_bNamedPixelShaderDirty = true;
	BindTexture( SHADER_SAMPLER0, group.alphaTexture );
	CUtlVector<unsigned char> &bytes = m_Retained.alphaBlock;
	bytes.CopyArray( learned.psBlock.Base(), learned.psBlock.Count() );
	const float threshold[4] = { group.alphaRef, group.alphaRef, group.alphaRef, group.alphaRef };
	memcpy( bytes.Base() + learned.alphaOffset, threshold, learned.alphaBytes );
	dx12native::NativeCBufferWriteDX12 write{ dx12native::kDX12NativeCBufferWriteMagic, dx12native::kDX12NativeCBufferVersion,
		dx12native::kStagePixel, 1, 1u, uint32( bytes.Count() ), learned.layoutHash, bytes.Base(), learned.legacyMap };
	ApplyNativeCBufferWrite( write, true );
	return true;
}
} // namespace shaderapidx12
