// Surface helpers shared with depth, face and static prop recording.
#pragma once

#include "studio_internal.h"

namespace studio
{
void InitStudioDepth();
void ShutdownStudioDepth();
IMaterial *ResolveStudioDepthMaterial( IMaterial &original, bool ssao );
void DrawDepthGeometry( IMatRenderContext &ctx, const CStudioPacket &draw, const CPreparedStrip &strip,
                        CStudioScratch &scratch, IMaterial &depth );
bool StudioDepthNeedsDynamicGeometry( const CStudioPacket &draw, const CPreparedStrip &strip,
                                      const CStudioScratch &scratch, IMaterial &depth );
IMaterial *DecalWireframeMaterial();
} // namespace studio
