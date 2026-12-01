// Counts tier0 allocation requests on the DX12 recording owner between frame boundaries.
#pragma once

namespace shaderapidx12
{
void BeginRenderAllocFrame();
void FinishRenderAllocFrame();
void SetRenderAllocOwner( bool active );
void PrintRenderAllocStats( unsigned nFrames );
void ShutdownRenderAllocStats();
}
