// Client scheduling for the SSR graph and its forward readers.
#pragma once

class IMatRenderContext;
class IMatRenderContextDX12;
class IMaterialSystem;
class IMaterialSystemHardwareConfig;
class ITexture;
struct Rect_t;

void SSRDX12_Init( IMaterialSystem *materials, IMaterialSystemHardwareConfig *hardware );
void SSRDX12_Shutdown();
void SSRDX12_LevelShutdown();
bool SSRDX12_Enabled();
bool SSRDX12_WaterEnabled();
void SSRDX12_BeginFrame( IMatRenderContextDX12 &native );
void SSRDX12_PrepareTargets( IMatRenderContextDX12 &native, const Rect_t &rect );
void SSRDX12_BeginWater( IMatRenderContext *context, IMatRenderContextDX12 &native, ITexture *opaqueColor );
void SSRDX12_EndWater( IMatRenderContextDX12 &native );
void SSRDX12_Draw( IMatRenderContext *context, IMatRenderContextDX12 &native, bool motion );
void SSRDX12_BeginForward( IMatRenderContext *context, IMatRenderContextDX12 &native, bool viewModel );
void SSRDX12_EndForward( IMatRenderContextDX12 &native );
bool SSRDX12_HasRawTrace();
void SSRDX12_SetAmbientOcclusion( ITexture *ao, int width, int height, bool packed, bool viewModel );
