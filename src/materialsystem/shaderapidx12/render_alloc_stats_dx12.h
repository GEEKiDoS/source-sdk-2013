// Counts tier0 allocation requests on the DX12 recording owner between frame boundaries.
#pragma once

namespace shaderapidx12
{
void BeginRenderAllocFrame();
void FinishRenderAllocFrame();
void CancelRenderAllocFrame();
void PrintRenderAllocStats( unsigned nFrames );
void ShutdownRenderAllocStats();
}
