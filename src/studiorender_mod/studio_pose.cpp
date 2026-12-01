// Builds the draw's model-to-world skinning matrices from the prepared inverse binds.
#include "studio_internal.h"

namespace studio
{
void BuildPose( const CPreparedModel &model, int lod, const matrix3x4_t *pBones, matrix3x4_t *pPose )
{
	if ( model.m_Flags & STUDIOHDR_FLAGS_STATIC_PROP )
	{
		pPose[0] = pBones[0];
		return;
	}

	const CStudioRange range = model.m_Lods[lod].m_PoseBones;
	for ( int i = range.m_First; i < range.m_First + range.m_Count; ++i )
	{
		const int bone = model.m_PoseBones[i];
		ConcatTransforms( pBones[bone], model.m_InverseBinds[bone], pPose[bone] );
	}
}
} // namespace studio
