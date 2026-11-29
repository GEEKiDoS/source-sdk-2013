//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: IStudioRender::LoadModel wrapper converting INS2/CS:GO v49
//          33-byte StripGroupHeader_t / 35-byte StripHeader_t .dx90.vtx
//          buffers to SDK2013 25-byte / 27-byte layout on the fly.
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_studiorender_vtx.h"
#include "istudiorender.h"
#include "optimize.h"
#include "utlbuffer.h"
#include "utlvector.h"

#ifdef _WIN32
#include "winlite.h"
#endif

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

#pragma pack( push, 1 )
struct Vtx49_StripHeader_t
{
	int numIndices;
	int indexOffset;
	int numVerts;
	int vertOffset;
	short numBones;
	unsigned char flags;
	int numBoneStateChanges;
	int boneStateChangeOffset;
	int numTopologyIndices;
	int topologyOffset;
};

struct Vtx49_StripGroupHeader_t
{
	int numVerts;
	int vertOffset;
	int numIndices;
	int indexOffset;
	int numStrips;
	int stripOffset;
	unsigned char flags;
	int numTopologyIndices;
	int topologyOffset;
};
#pragma pack( pop )

static_assert( sizeof( Vtx49_StripHeader_t ) == 35, "Vtx49_StripHeader_t must be 35 bytes" );
static_assert( sizeof( Vtx49_StripGroupHeader_t ) == 33, "Vtx49_StripGroupHeader_t must be 33 bytes" );
static_assert( sizeof( OptimizedModel::StripHeader_t ) == 27, "SDK2013 StripHeader_t must be 27 bytes" );
static_assert( sizeof( OptimizedModel::StripGroupHeader_t ) == 25, "SDK2013 StripGroupHeader_t must be 25 bytes" );

namespace
{

typedef bool ( __fastcall *LoadModel_t )( IStudioRender *pThis, studiohdr_t *pStudioHdr, void *pVtxData, studiohwdata_t *pHardwareData );

constexpr int kLoadModelVtableSlot = 10; // IAppSystem(5) + BeginFrame/EndFrame/Mat_Stub/UpdateConfig/GetCurrentConfig(5)
void **s_pVtableSlot = NULL;
LoadModel_t s_pfnOrigLoadModel = NULL;

// Detect whether pVtxData uses the 33-byte StripGroupHeader_t / 35-byte StripHeader_t layout.
static bool IsVtx49TopologyFormat( const studiohdr_t *pStudioHdr, const byte *pSrc )
{
	if ( !pStudioHdr || !pSrc )
		return false;

	const OptimizedModel::FileHeader_t *pHdr = reinterpret_cast<const OptimizedModel::FileHeader_t *>( pSrc );
	if ( pHdr->version != OPTIMIZED_MODEL_FILE_VERSION || pHdr->numBodyParts <= 0 || pHdr->bodyPartOffset <= 0 )
		return false;

	// Check consecutive strip groups across meshes or within a mesh:
	// in 33B format, adjacent StripGroupHeader_t entries are separated by 33 bytes (or multiple of 33).
	const byte *pPrevSG = NULL;
	for ( int bp = 0; bp < pHdr->numBodyParts; ++bp )
	{
		const OptimizedModel::BodyPartHeader_t *pBP = pHdr->pBodyPart( bp );
		for ( int m = 0; m < pBP->numModels; ++m )
		{
			const OptimizedModel::ModelHeader_t *pM = pBP->pModel( m );
			for ( int l = 0; l < pM->numLODs; ++l )
			{
				const OptimizedModel::ModelLODHeader_t *pL = pM->pLOD( l );
				for ( int me = 0; me < pL->numMeshes; ++me )
				{
					const OptimizedModel::MeshHeader_t *pMesh = pL->pMesh( me );
					if ( pMesh->numStripGroups <= 0 )
						continue;
					const byte *pSG = reinterpret_cast<const byte *>( pMesh ) + pMesh->stripGroupHeaderOffset;
					if ( pPrevSG != NULL )
					{
						ptrdiff_t diff = pSG - pPrevSG;
						if ( diff > 0 )
						{
							if ( ( diff % 33 ) == 0 && ( diff % 25 ) != 0 )
								return true;
							if ( ( diff % 25 ) == 0 && ( diff % 33 ) != 0 )
								return false;
						}
					}
					// Also validate strip0 inside this strip group if it has >= 2 strips
					const Vtx49_StripGroupHeader_t *pSG49 = reinterpret_cast<const Vtx49_StripGroupHeader_t *>( pSG );
					if ( pSG49->numStrips >= 1 && pSG49->stripOffset > 0 )
					{
						const Vtx49_StripHeader_t *pSt49 = reinterpret_cast<const Vtx49_StripHeader_t *>( pSG + pSG49->stripOffset );
						if ( pSt49->numIndices == pSG49->numIndices && pSt49->numVerts == pSG49->numVerts && pSG49->numStrips == 1 )
						{
							// Check if next mesh's strip0 is 35B away vs 27B away on next iteration
						}
					}
					pPrevSG = pSG;
				}
			}
		}
	}

	// Fallback for single-mesh v49 models: check if stripGroup->flags has only valid low bits
	// and strip0->numIndices matches stripGroup->numIndices when read at 33B vs 25B.
	const OptimizedModel::BodyPartHeader_t *pBP = pHdr->pBodyPart( 0 );
	if ( pBP->numModels > 0 )
	{
		const OptimizedModel::ModelHeader_t *pM = pBP->pModel( 0 );
		if ( pM->numLODs > 0 )
		{
			const OptimizedModel::ModelLODHeader_t *pL = pM->pLOD( 0 );
			if ( pL->numMeshes > 0 )
			{
				const OptimizedModel::MeshHeader_t *pMesh = pL->pMesh( 0 );
				if ( pMesh->numStripGroups >= 2 )
				{
					const byte *pSG = reinterpret_cast<const byte *>( pMesh ) + pMesh->stripGroupHeaderOffset;
					const Vtx49_StripGroupHeader_t *pSG1_49 = reinterpret_cast<const Vtx49_StripGroupHeader_t *>( pSG + 33 );
					const OptimizedModel::StripGroupHeader_t *pSG1_48 = reinterpret_cast<const OptimizedModel::StripGroupHeader_t *>( pSG + 25 );
					const bool b49Ok = ( pSG1_49->numVerts >= 0 && pSG1_49->numIndices >= 0 && pSG1_49->numStrips >= 0 && pSG1_49->numStrips < 4096 );
					const bool b48Ok = ( pSG1_48->numVerts >= 0 && pSG1_48->numIndices >= 0 && pSG1_48->numStrips >= 0 && pSG1_48->numStrips < 4096 );
					if ( b49Ok && !b48Ok )
						return true;
				}
			}
		}
	}
	return false;
}

static bool ConvertVtx49ToSdk2013( const byte *pSrc, CUtlBuffer &outBuf )
{
	const OptimizedModel::FileHeader_t *pSrcHdr = reinterpret_cast<const OptimizedModel::FileHeader_t *>( pSrc );
	outBuf.Purge();

	// Reserve header
	OptimizedModel::FileHeader_t dstHdr = *pSrcHdr;
	dstHdr.bodyPartOffset = sizeof( OptimizedModel::FileHeader_t );
	dstHdr.materialReplacementListOffset = 0;
	outBuf.Put( &dstHdr, sizeof( dstHdr ) );

	const int nBPs = pSrcHdr->numBodyParts;
	const int bpBaseOff = outBuf.TellPut();
	CUtlVector<OptimizedModel::BodyPartHeader_t> dstBPs;
	dstBPs.SetCount( nBPs );
	for ( int i = 0; i < nBPs; ++i )
		dstBPs[i] = *pSrcHdr->pBodyPart( i );
	outBuf.Put( dstBPs.Base(), nBPs * sizeof( OptimizedModel::BodyPartHeader_t ) );

	// Emit Models
	CUtlVector<int> modelOffsets;
	modelOffsets.SetCount( nBPs );
	for ( int bp = 0; bp < nBPs; ++bp )
	{
		const OptimizedModel::BodyPartHeader_t *pSrcBP = pSrcHdr->pBodyPart( bp );
		const int curOff = outBuf.TellPut();
		modelOffsets[bp] = curOff;
		reinterpret_cast<OptimizedModel::BodyPartHeader_t *>( (byte *)outBuf.Base() + bpBaseOff + bp * sizeof( OptimizedModel::BodyPartHeader_t ) )->modelOffset =
			curOff - ( bpBaseOff + bp * (int)sizeof( OptimizedModel::BodyPartHeader_t ) );

		for ( int m = 0; m < pSrcBP->numModels; ++m )
		{
			OptimizedModel::ModelHeader_t mh = *pSrcBP->pModel( m );
			outBuf.Put( &mh, sizeof( mh ) );
		}
	}

	// Emit LODs
	struct LodRef_t { const OptimizedModel::ModelLODHeader_t *pSrcLod; int dstLodOff; };
	CUtlVector<LodRef_t> lodRefs;
	for ( int bp = 0; bp < nBPs; ++bp )
	{
		const OptimizedModel::BodyPartHeader_t *pSrcBP = pSrcHdr->pBodyPart( bp );
		for ( int m = 0; m < pSrcBP->numModels; ++m )
		{
			const OptimizedModel::ModelHeader_t *pSrcM = pSrcBP->pModel( m );
			const int mOff = modelOffsets[bp] + m * (int)sizeof( OptimizedModel::ModelHeader_t );
			const int lodBase = outBuf.TellPut();
			reinterpret_cast<OptimizedModel::ModelHeader_t *>( (byte *)outBuf.Base() + mOff )->lodOffset = lodBase - mOff;

			for ( int l = 0; l < pSrcM->numLODs; ++l )
			{
				const OptimizedModel::ModelLODHeader_t *pSrcL = pSrcM->pLOD( l );
				LodRef_t ref;
				ref.pSrcLod = pSrcL;
				ref.dstLodOff = outBuf.TellPut();
				lodRefs.AddToTail( ref );
				OptimizedModel::ModelLODHeader_t lh = *pSrcL;
				outBuf.Put( &lh, sizeof( lh ) );
			}
		}
	}

	// Emit Meshes
	struct MeshRef_t { const OptimizedModel::MeshHeader_t *pSrcMesh; int dstMeshOff; };
	CUtlVector<MeshRef_t> meshRefs;
	for ( int i = 0; i < lodRefs.Count(); ++i )
	{
		const OptimizedModel::ModelLODHeader_t *pSrcL = lodRefs[i].pSrcLod;
		const int meshBase = outBuf.TellPut();
		reinterpret_cast<OptimizedModel::ModelLODHeader_t *>( (byte *)outBuf.Base() + lodRefs[i].dstLodOff )->meshOffset =
			meshBase - lodRefs[i].dstLodOff;

		for ( int me = 0; me < pSrcL->numMeshes; ++me )
		{
			const OptimizedModel::MeshHeader_t *pSrcMesh = pSrcL->pMesh( me );
			MeshRef_t mref;
			mref.pSrcMesh = pSrcMesh;
			mref.dstMeshOff = outBuf.TellPut();
			meshRefs.AddToTail( mref );
			OptimizedModel::MeshHeader_t mh = *pSrcMesh;
			outBuf.Put( &mh, sizeof( mh ) );
		}
	}

	// Emit StripGroups (33B -> 25B)
	struct SGRef_t { const Vtx49_StripGroupHeader_t *pSrcSG; int dstSGOff; };
	CUtlVector<SGRef_t> sgRefs;
	for ( int i = 0; i < meshRefs.Count(); ++i )
	{
		const OptimizedModel::MeshHeader_t *pSrcMesh = meshRefs[i].pSrcMesh;
		const int sgBase = outBuf.TellPut();
		reinterpret_cast<OptimizedModel::MeshHeader_t *>( (byte *)outBuf.Base() + meshRefs[i].dstMeshOff )->stripGroupHeaderOffset =
			sgBase - meshRefs[i].dstMeshOff;

		const byte *pSrcSGBase = reinterpret_cast<const byte *>( pSrcMesh ) + pSrcMesh->stripGroupHeaderOffset;
		for ( int sg = 0; sg < pSrcMesh->numStripGroups; ++sg )
		{
			const Vtx49_StripGroupHeader_t *pSrcSG = reinterpret_cast<const Vtx49_StripGroupHeader_t *>( pSrcSGBase + sg * sizeof( Vtx49_StripGroupHeader_t ) );
			SGRef_t sref;
			sref.pSrcSG = pSrcSG;
			sref.dstSGOff = outBuf.TellPut();
			sgRefs.AddToTail( sref );

			OptimizedModel::StripGroupHeader_t dstSG;
			dstSG.numVerts = pSrcSG->numVerts;
			dstSG.vertOffset = 0;
			dstSG.numIndices = pSrcSG->numIndices;
			dstSG.indexOffset = 0;
			dstSG.numStrips = pSrcSG->numStrips;
			dstSG.stripOffset = 0;
			dstSG.flags = pSrcSG->flags;
			outBuf.Put( &dstSG, sizeof( dstSG ) );
		}
	}

	// Emit Strips (35B -> 27B), Verts, Indices, BoneStateChanges per StripGroup
	struct StripRef_t { const Vtx49_StripHeader_t *pSrcSt; int dstStOff; };
	CUtlVector<StripRef_t> stripRefs;
	for ( int i = 0; i < sgRefs.Count(); ++i )
	{
		const Vtx49_StripGroupHeader_t *pSrcSG = sgRefs[i].pSrcSG;
		const int dstSGOff = sgRefs[i].dstSGOff;

		// Strips
		const int stripBase = outBuf.TellPut();
		reinterpret_cast<OptimizedModel::StripGroupHeader_t *>( (byte *)outBuf.Base() + dstSGOff )->stripOffset = stripBase - dstSGOff;
		const byte *pSrcStBase = reinterpret_cast<const byte *>( pSrcSG ) + pSrcSG->stripOffset;
		for ( int st = 0; st < pSrcSG->numStrips; ++st )
		{
			const Vtx49_StripHeader_t *pSrcSt = reinterpret_cast<const Vtx49_StripHeader_t *>( pSrcStBase + st * sizeof( Vtx49_StripHeader_t ) );
			StripRef_t stref;
			stref.pSrcSt = pSrcSt;
			stref.dstStOff = outBuf.TellPut();
			stripRefs.AddToTail( stref );

			OptimizedModel::StripHeader_t dstSt;
			dstSt.numIndices = pSrcSt->numIndices;
			dstSt.indexOffset = pSrcSt->indexOffset;
			dstSt.numVerts = pSrcSt->numVerts;
			dstSt.vertOffset = pSrcSt->vertOffset;
			dstSt.numBones = pSrcSt->numBones;
			dstSt.flags = pSrcSt->flags;
			dstSt.numBoneStateChanges = pSrcSt->numBoneStateChanges;
			dstSt.boneStateChangeOffset = 0;
			outBuf.Put( &dstSt, sizeof( dstSt ) );
		}

		// Verts (9 bytes each)
		if ( pSrcSG->numVerts > 0 )
		{
			const int vertBase = outBuf.TellPut();
			reinterpret_cast<OptimizedModel::StripGroupHeader_t *>( (byte *)outBuf.Base() + dstSGOff )->vertOffset = vertBase - dstSGOff;
			const byte *pSrcVerts = reinterpret_cast<const byte *>( pSrcSG ) + pSrcSG->vertOffset;
			outBuf.Put( pSrcVerts, pSrcSG->numVerts * sizeof( OptimizedModel::Vertex_t ) );
		}

		// Indices (2 bytes each)
		if ( pSrcSG->numIndices > 0 )
		{
			const int idxBase = outBuf.TellPut();
			reinterpret_cast<OptimizedModel::StripGroupHeader_t *>( (byte *)outBuf.Base() + dstSGOff )->indexOffset = idxBase - dstSGOff;
			const byte *pSrcIdx = reinterpret_cast<const byte *>( pSrcSG ) + pSrcSG->indexOffset;
			outBuf.Put( pSrcIdx, pSrcSG->numIndices * sizeof( unsigned short ) );
		}
	}

	// Emit BoneStateChanges
	for ( int i = 0; i < stripRefs.Count(); ++i )
	{
		const Vtx49_StripHeader_t *pSrcSt = stripRefs[i].pSrcSt;
		if ( pSrcSt->numBoneStateChanges > 0 )
		{
			const int bscBase = outBuf.TellPut();
			reinterpret_cast<OptimizedModel::StripHeader_t *>( (byte *)outBuf.Base() + stripRefs[i].dstStOff )->boneStateChangeOffset =
				bscBase - stripRefs[i].dstStOff;
			const byte *pSrcBSC = reinterpret_cast<const byte *>( pSrcSt ) + pSrcSt->boneStateChangeOffset;
			outBuf.Put( pSrcBSC, pSrcSt->numBoneStateChanges * sizeof( OptimizedModel::BoneStateChangeHeader_t ) );
		}
	}

	// Emit MaterialReplacementLists (if present)
	if ( pSrcHdr->numLODs > 0 && pSrcHdr->materialReplacementListOffset > 0 )
	{
		const int mrlBase = outBuf.TellPut();
		reinterpret_cast<OptimizedModel::FileHeader_t *>( outBuf.Base() )->materialReplacementListOffset = mrlBase;

		const int nLods = pSrcHdr->numLODs;
		for ( int l = 0; l < nLods; ++l )
		{
			OptimizedModel::MaterialReplacementListHeader_t listHdr = *pSrcHdr->pMaterialReplacementList( l );
			listHdr.replacementOffset = 0;
			outBuf.Put( &listHdr, sizeof( listHdr ) );
		}

		for ( int l = 0; l < nLods; ++l )
		{
			const OptimizedModel::MaterialReplacementListHeader_t *pSrcList = pSrcHdr->pMaterialReplacementList( l );
			if ( pSrcList->numReplacements <= 0 )
				continue;
			const int repBase = outBuf.TellPut();
			const int listOff = mrlBase + l * (int)sizeof( OptimizedModel::MaterialReplacementListHeader_t );
			reinterpret_cast<OptimizedModel::MaterialReplacementListHeader_t *>( (byte *)outBuf.Base() + listOff )->replacementOffset =
				repBase - listOff;

			for ( int r = 0; r < pSrcList->numReplacements; ++r )
			{
				OptimizedModel::MaterialReplacementHeader_t rep = *pSrcList->pMaterialReplacement( r );
				rep.replacementMaterialNameOffset = 0;
				outBuf.Put( &rep, sizeof( rep ) );
			}
			for ( int r = 0; r < pSrcList->numReplacements; ++r )
			{
				const OptimizedModel::MaterialReplacementHeader_t *pSrcRep = pSrcList->pMaterialReplacement( r );
				const char *pszName = const_cast<OptimizedModel::MaterialReplacementHeader_t *>( pSrcRep )->pMaterialReplacementName();
				const int strOff = outBuf.TellPut();
				const int repOff = repBase + r * (int)sizeof( OptimizedModel::MaterialReplacementHeader_t );
				reinterpret_cast<OptimizedModel::MaterialReplacementHeader_t *>( (byte *)outBuf.Base() + repOff )->replacementMaterialNameOffset =
					strOff - repOff;
				outBuf.PutString( pszName ? pszName : "" );
			}
		}
	}

	return true;
}

static bool __fastcall Hook_StudioRender_LoadModel( IStudioRender *pThis, studiohdr_t *pStudioHdr, void *pVtxData, studiohwdata_t *pHardwareData )
{
	if ( pStudioHdr && pVtxData && IsVtx49TopologyFormat( pStudioHdr, reinterpret_cast<const byte *>( pVtxData ) ) )
	{
		CUtlBuffer converted;
		if ( ConvertVtx49ToSdk2013( reinterpret_cast<const byte *>( pVtxData ), converted ) )
		{
			Msg( "[L4I2] VTX49->SDK2013 converted %s (%d bytes)\n", pStudioHdr->name, converted.TellPut() );
			return s_pfnOrigLoadModel( pThis, pStudioHdr, converted.Base(), pHardwareData );
		}
	}
	return s_pfnOrigLoadModel( pThis, pStudioHdr, pVtxData, pHardwareData );
}

} // namespace

void INS2_InstallStudioRenderVtxWrapper()
{
#ifdef _WIN32
	if ( s_pVtableSlot != NULL || !g_pStudioRender )
		return;

	void **pVtable = *reinterpret_cast<void ***>( g_pStudioRender );
	void **pSlot = &pVtable[kLoadModelVtableSlot];

	DWORD oldProtect = 0;
	if ( !VirtualProtect( pSlot, sizeof( void * ), PAGE_EXECUTE_READWRITE, &oldProtect ) )
	{
		Warning( "[L4I2] INS2_InstallStudioRenderVtxWrapper: VirtualProtect failed (%lu)\n", GetLastError() );
		return;
	}

	s_pfnOrigLoadModel = reinterpret_cast<LoadModel_t>( *pSlot );
	*pSlot = reinterpret_cast<void *>( &Hook_StudioRender_LoadModel );
	s_pVtableSlot = pSlot;

	DWORD ignored = 0;
	VirtualProtect( pSlot, sizeof( void * ), oldProtect, &ignored );
	Msg( "[L4I2] Installed IStudioRender::LoadModel VTX49->SDK2013 converter wrapper.\n" );
#endif
}

void INS2_RemoveStudioRenderVtxWrapper()
{
#ifdef _WIN32
	if ( s_pVtableSlot == NULL || s_pfnOrigLoadModel == NULL )
		return;

	DWORD oldProtect = 0;
	if ( VirtualProtect( s_pVtableSlot, sizeof( void * ), PAGE_EXECUTE_READWRITE, &oldProtect ) )
	{
		*s_pVtableSlot = reinterpret_cast<void *>( s_pfnOrigLoadModel );
		DWORD ignored = 0;
		VirtualProtect( s_pVtableSlot, sizeof( void * ), oldProtect, &ignored );
	}
	s_pVtableSlot = NULL;
	s_pfnOrigLoadModel = NULL;
#endif
}
