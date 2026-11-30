# DX12 renderer ABI call surface

Windows x64, Source SDK Base 2013 Multiplayer, i5-9400F / GTX 1050. Each column is a fresh launch,
counted from startup through orderly exit, not an isolated interval or a benchmark. Runs were
windowed at 1280×720, with `fps_max 60`, using the locked worktree deployment. `—` means no calls
recorded in a completed run; `n/a` means no valid data. Slot numbers are zero-based MSVC x64 slots.
Attribution is the module containing the return address, so tail calls may move attribution upstream.
Inline, devirtualized and direct calls do not go through the instrumented vtables. `ICvar` is a shared
vstdlib singleton; those calls cannot be attributed to acquisition through the material factory.
The SDK PE timestamps were `0x67B40F5D` (material system) and `0x67B40F47` (studio renderer).
Raw `abi_surface_*.tsv` output is written to `L4D2_ABI_SURFACE_DIR` (working directory if unset).
Raw captures and JPEGs below are under `C:/l4d2_scratch/Rewrite/Stage0Shim/`.

## Scenarios and stock comparison

| Column | Exercise | Result | Calls, all modules |
|---|---|---|---:|
| menu | Main menu, approximately 13 s after the window and console came up. | Captured | 2,663,978 |
| c1m1 | `c1m1_hotel` load and approximately 13 s in-map. | Captured | 40,106,715 |
| c1m2 | `c1m2_streets` load and approximately 13 s in-map. | Captured | 29,170,569 |
| c1m3 | `c1m3_mall` load and approximately 13 s in-map. | Captured | 42,203,450 |
| c1m4 | `c1m4_atrium` load and approximately 13 s in-map. | Captured | 34,549,447 |
| demo | Installed `test.dem` (`c1m1_hotel`, 981 ticks, 16.35 s in header), through the engine termination marker. | Captured | 6,951,385 |
| survival | `c1m2_streets`, Survival forced start, 60 s wall-clock (HUD: 57.59 s; player invulnerable). | Captured | 448,693,707 |
| video | `media/valve.bik` through the video panel completion command. | Captured | 1,853,369 |
| change | `c1m1_hotel` load, then `changelevel c1m2_streets` and 8 s after activation. | Captured | 13,826,998 |

The engine reported `Missing end tag in demo file` and ended playback. The `demo` column is real call traffic through that termination, not evidence that the entire recording played normally.
The same diagnostic occurred with both SDK DLLs selected.

The SDK material factory registers `VMaterialSystem082` and `080` (same object),
`VMaterialSystemStub001`, `VMaterialSystemConfig002` (data), `MaterialSystemHardwareConfig012`,
`ShaderSystem002`, `ShaderDLL004`, `COLORCORRECTION_VERSION_1`, `VEngineCvar004`,
and `replace_proxy_IMaterialProxy003`. The studio factory registers `VStudioRender025`.
Factory rows count requests through the shim, not stock-local factory calls. Both DLLs forward `cvar` data.

- Both `-stock*` switches: passed module, exit-dump and clean-exit checks.

- `-stockmaterialsystem` alone: passed module, exit-dump and clean-exit checks.

- `-stockstudiorender` alone: passed module, exit-dump and clean-exit checks.

- `-dx9`: passed module, exit-dump and clean-exit checks.

- Live c1m1 spawn camera, shim vs. stock: `capture_1796067433447480200/shimpair/roof.jpg` and `capture_1796067433447480200/stock/roof.jpg`: mean absolute channel difference 2.060/255, 13.1% of pixels identical.
- Same pose, stock vs. a second stock run: `capture_1796067433447480200/stock/roof.jpg` and `capture_1796067433447480200/stockrepeat/roof.jpg`: mean absolute channel difference 2.581/255, 7.6% of pixels identical.
- No rendering difference was visible in the matched shim/stock images. Their mean difference
  was smaller than between the two stock runs.
- Both c1m1 runs logged the native 256-bone patch.
- Both c1m1 runs logged the native 32 MiB queue arenas (2/2).

## Calls per module and scenario

### `engine.dll`

| Interface · slot · method | menu | c1m1 | c1m2 | c1m3 | c1m4 | demo | survival | video | change |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `IColorCorrectionSystem` · 2 · `AddLookup` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IColorCorrectionSystem` · 3 · `RemoveLookup` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IColorCorrectionSystem` · 13 · `GetLookup` | 98304 | 196608 | 196608 | 196608 | 196608 | 163840 | 196608 | 98304 | 229376 |
| `IColorCorrectionSystem` · 26 · `SetResetable` | 3 | 3 | 3 | 3 | 3 | 3 | 3 | 3 | 3 |
| `ICvar` · 2 · `QueryInterface` | 26 | 26 | 26 | 26 | 26 | 26 | 26 | 26 | 26 |
| `ICvar` · 3 · `Init` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 4 · `Shutdown` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 5 · `AllocateDLLIdentifier` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 6 · `RegisterConCommand` | 989 | 990 | 990 | 990 | 990 | 989 | 990 | 989 | 989 |
| `ICvar` · 7 · `UnregisterConCommand` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 8 · `UnregisterConCommands` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 11 · `FindCommandBase` | 192 | 244 | 244 | 241 | 244 | 246 | 256 | 196 | 225 |
| `ICvar` · 13 · `FindVar` | 145 | 329 | 329 | 328 | 329 | 184 | 336 | 145 | 342 |
| `ICvar` · 17 · `GetCommands` | 2 | 5 | 5 | 5 | 5 | 2 | 5 | 2 | 7 |
| `ICvar` · 18 · `InstallGlobalChangeCallback` | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| `ICvar` · 20 · `CallGlobalChangeCallbacks` | 25 | 91 | 212 | 218 | 68 | 40 | 5075 | 31 | 37 |
| `ICvar` · 23 · `ConsoleColorPrintf` | 339 | 1032 | 795 | 1283 | 849 | 893 | 879 | 345 | 1194 |
| `ICvar` · 27 · `InstallCVarQuery` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 33 · `ProcessQueuedMaterialThreadConVarSets` | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| `IIndexBuffer` · 10 · `ModifyEnd` | — | 86 | 338 | 76 | 38 | 86 | 338 | — | 424 |
| `IMatRenderContext` · 1 · `Release` | 2442 | 184735 | 124791 | 199991 | 174782 | 833 | 4103759 | 3026 | 5045 |
| `IMatRenderContext` · 2 · `BeginRender` | 1834 | 128911 | 94600 | 158853 | 113936 | 699 | 2577611 | 2272 | 4942 |
| `IMatRenderContext` · 3 · `EndRender` | 1834 | 128911 | 94600 | 158853 | 113936 | 699 | 2577611 | 2272 | 4942 |
| `IMatRenderContext` · 5 · `BindLocalCubemap` | — | 12887 | 7429 | 25239 | 15196 | 1 | 184327 | — | 2 |
| `IMatRenderContext` · 7 · `GetRenderTarget` | — | 2013 | 4913 | 4389 | 8016 | — | 83607 | — | — |
| `IMatRenderContext` · 8 · `GetRenderTargetDimensions` | 4 | 1079 | 819 | 823 | 1455 | 4 | 10444 | 4 | 4 |
| `IMatRenderContext` · 9 · `Bind` | 4 | 30593 | 26585 | 28867 | 38242 | 4 | 418886 | 4 | 4 |
| `IMatRenderContext` · 10 · `BindLightmapPage` | — | 23457 | 23469 | 27460 | 36374 | — | 400634 | — | — |
| `IMatRenderContext` · 11 · `DepthRange` | 1 | 2014 | 2115 | 2100 | 3609 | 1 | 36260 | 1 | 1 |
| `IMatRenderContext` · 12 · `ClearBuffers` | 610 | 1505 | 1485 | 1616 | 1448 | 163 | 3927 | 756 | 1518 |
| `IMatRenderContext` · 14 · `SetAmbientLight` | — | 26166 | 11036 | 14371 | 24790 | — | 661221 | — | — |
| `IMatRenderContext` · 20 · `MatrixMode` | 16 | 39816 | 29768 | 87610 | 36222 | 16 | 360080 | 16 | 16 |
| `IMatRenderContext` · 21 · `PushMatrix` | 8 | 19908 | 14884 | 43805 | 18111 | 8 | 180040 | 8 | 8 |
| `IMatRenderContext` · 22 · `PopMatrix` | 8 | 19908 | 14884 | 43805 | 18111 | 8 | 180040 | 8 | 8 |
| `IMatRenderContext` · 24 · `LoadMatrix` | — | 6827 | 5342 | 36425 | 7216 | — | 84429 | — | — |
| `IMatRenderContext` · 30 · `GetMatrix` | — | — | 1168 | 1184 | 3712 | — | 39872 | — | — |
| `IMatRenderContext` · 31 · `LoadIdentity` | 8 | 11068 | 7428 | 5281 | 7287 | 8 | 59352 | 8 | 8 |
| `IMatRenderContext` · 32 · `Ortho` | — | 716 | 494 | 496 | 812 | — | 5298 | — | — |
| `IMatRenderContext` · 37 · `Scale` | — | 716 | 494 | 496 | 812 | — | 5298 | — | — |
| `IMatRenderContext` · 38 · `Viewport` | 609 | 1862 | 1658 | 1789 | 1621 | 162 | 4083 | 755 | 1517 |
| `IMatRenderContext` · 39 · `GetViewport` | 612 | 2307 | 1908 | 2040 | 2190 | 165 | 6735 | 758 | 1520 |
| `IMatRenderContext` · 41 · `SetHeightClipMode` | — | 708 | 494 | 496 | 812 | — | 5298 | — | — |
| `IMatRenderContext` · 54 · `CreateStaticMesh` | — | 2455 | 2799 | 5616 | 1765 | 6 | 2799 | — | 30 |
| `IMatRenderContext` · 55 · `DestroyStaticMesh` | — | 2455 | 2799 | 5616 | 1765 | 6 | 2799 | — | 30 |
| `IMatRenderContext` · 56 · `GetDynamicMesh` | 4 | 14008 | 9638 | 13131 | 28861 | 4 | 275807 | 4 | 4 |
| `IMatRenderContext` · 72 · `ClearColor3ub` | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| `IMatRenderContext` · 77 · `ComputePixelWidthOfSphere` | — | 81260 | 49043 | 115009 | 56062 | — | 1553085 | — | — |
| `IMatRenderContext` · 83 · `SetFlashlightMode` | — | — | 9886 | 6648 | 12528 | — | 166396 | — | — |
| `IMatRenderContext` · 84 · `SetFlashlightState` | — | — | 3125 | 2216 | 4176 | — | 52813 | — | — |
| `IMatRenderContext` · 85 · `GetHeightClipMode` | — | 354 | 247 | 248 | 406 | — | 2649 | — | — |
| `IMatRenderContext` · 101 · `ReadPixelsAndStretch` | — | — | — | — | — | — | 1 | — | — |
| `IMatRenderContext` · 102 · `GetWindowSize` | — | 2211 | 1530 | 1545 | 2484 | — | 18317 | — | — |
| `IMatRenderContext` · 105 · `PushRenderTargetAndViewport` | — | 2013 | 2114 | 2099 | 3608 | — | 36259 | — | — |
| `IMatRenderContext` · 106 · `PushRenderTargetAndViewport` | — | 716 | 494 | 496 | 812 | — | 5298 | — | — |
| `IMatRenderContext` · 109 · `PopRenderTargetAndViewport` | — | 2729 | 2608 | 2595 | 4420 | — | 41557 | — | — |
| `IMatRenderContext` · 130 · `GetMaxVerticesToRender` | — | 3643 | 5834 | 7766 | 42617 | 191 | 190224 | — | 337 |
| `IMatRenderContext` · 131 · `GetMaxIndicesToRender` | — | 19798 | 18891 | 22834 | 26456 | — | 262781 | — | — |
| `IMatRenderContext` · 132 · `DisableAllLocalLights` | — | 4764 | 2032 | 2497 | 3908 | — | 36762 | — | — |
| `IMatRenderContext` · 133 · `CompareMaterialCombos` | — | 1607 | 1288 | 2010 | 2040 | 1607 | 1288 | — | 2866 |
| `IMatRenderContext` · 135 · `SetFlashlightStateEx` | — | — | 3383 | 2364 | 4640 | — | 57797 | — | — |
| `IMatRenderContext` · 143 · `BeginBatch` | — | 1070 | 494 | 496 | 812 | — | 5298 | — | — |
| `IMatRenderContext` · 144 · `BindBatch` | — | 1074 | 786 | 796 | 812 | — | 5298 | — | — |
| `IMatRenderContext` · 145 · `DrawBatch` | — | 13320 | 5236 | 10050 | 9380 | — | 37398 | — | — |
| `IMatRenderContext` · 146 · `EndBatch` | — | 1070 | 494 | 496 | 812 | — | 5298 | — | — |
| `IMatRenderContext` · 147 · `GetCallQueue` | — | 10793 | 7511 | 7083 | 6010 | — | 45954 | — | — |
| `IMatRenderContext` · 153 · `SetToneMappingScaleLinear` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMatRenderContext` · 157 · `SetLightingOrigin` | — | 24278 | 11920 | 16042 | 23658 | — | 641647 | — | — |
| `IMatRenderContext` · 158 · `SetScissorRect` | — | — | 6077 | 4064 | 10604 | — | 132148 | — | — |
| `IMatRenderContext` · 181 · `SetNonInteractivePacifierTexture` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMatRenderContext` · 182 · `SetNonInteractiveTempFullscreenBuffer` | 3 | 5 | 5 | 5 | 5 | 5 | 5 | 3 | 5 |
| `IMaterial` · 4 · `GetMappingWidth` | — | 102630 | 62886 | 122764 | 54738 | 110076 | 87052 | — | 161416 |
| `IMaterial` · 5 · `GetMappingHeight` | — | 102638 | 62886 | 122768 | 54740 | 107328 | 74930 | — | 161424 |
| `IMaterial` · 6 · `GetNumAnimationFrames` | — | 52 | 54 | 48 | 46 | 52 | 54 | — | 60 |
| `IMaterial` · 7 · `InMaterialPage` | — | 164 | — | 20 | 36 | 1124 | 1970 | — | 134 |
| `IMaterial` · 8 · `GetMaterialOffset` | — | — | — | 2 | — | 428 | 1108 | — | — |
| `IMaterial` · 9 · `GetMaterialScale` | — | — | — | 2 | — | 428 | 1108 | — | — |
| `IMaterial` · 10 · `GetMaterialPage` | — | — | — | 2 | — | 428 | 862 | — | — |
| `IMaterial` · 11 · `FindVar` | — | 654 | 1124 | 722 | 624 | 958 | 2616 | — | 1778 |
| `IMaterial` · 12 · `IncrementReferenceCount` | 60 | 10586 | 7604 | 14504 | 7276 | 9318 | 11582 | 60 | 14262 |
| `IMaterial` · 13 · `DecrementReferenceCount` | 64 | 10590 | 7608 | 14508 | 7280 | 9322 | 11586 | 64 | 14266 |
| `IMaterial` · 14 · `GetEnumerationID` | — | 632080 | 334216 | 732704 | 281724 | 632080 | 334216 | — | 969504 |
| `IMaterial` · 17 · `IsTranslucent` | — | 15282 | 15974 | 18932 | 9708 | 10400 | 471969 | — | 18524 |
| `IMaterial` · 18 · `IsAlphaTested` | — | 66540 | 45296 | 65428 | 30416 | 43360 | 1055834 | — | 68516 |
| `IMaterial` · 19 · `IsVertexLit` | — | 2062 | 2044 | 2256 | 1950 | — | 2010 | — | 4770 |
| `IMaterial` · 20 · `GetVertexFormat` | — | 22412 | 12914 | 25881 | 11620 | 22428 | 83329 | — | 35062 |
| `IMaterial` · 21 · `HasProxy` | — | 23742 | 14622 | 27658 | 13094 | 21680 | 14588 | — | 39028 |
| `IMaterial` · 24 · `NeedsPowerOfTwoFrameBufferTexture` | — | 23742 | 14622 | 27658 | 13094 | 21680 | 14588 | — | 39028 |
| `IMaterial` · 27 · `AlphaModulate` | — | — | 146 | 1392 | — | — | — | — | — |
| `IMaterial` · 28 · `ColorModulate` | — | — | 146 | 1392 | — | — | — | — | — |
| `IMaterial` · 29 · `SetMaterialVarFlag` | — | 2653 | 3108 | 5477 | 1767 | 2653 | 3108 | — | 5761 |
| `IMaterial` · 30 · `GetMaterialVarFlag` | — | 40132 | 21749 | 38129 | 16718 | 32520 | 69124 | — | 51387 |
| `IMaterial` · 31 · `GetReflectivity` | — | 520604 | 538344 | 1309094 | 369244 | — | 538344 | — | — |
| `IMaterial` · 32 · `GetPropertyFlag` | — | 65476 | 49890 | 95013 | 86350 | 18392 | 925018 | — | 28460 |
| `IMaterial` · 33 · `IsTwoSided` | — | 36904 | 18342 | 25454 | 11148 | 21680 | 113092 | — | 34258 |
| `IMaterial` · 40 · `ShaderParamCount` | — | 6782 | 3840 | 10810 | 4132 | 6782 | 3840 | — | 10622 |
| `IMaterial` · 41 · `GetShaderParams` | — | 6782 | 3840 | 10810 | 4132 | 6782 | 3840 | — | 10622 |
| `IMaterial` · 42 · `IsErrorMaterial` | 2 | 7388 | 4694 | 11486 | 4764 | 7388 | 4694 | 2 | 12034 |
| `IMaterial` · 44 · `GetAlphaModulation` | — | — | 73 | 696 | — | — | — | — | — |
| `IMaterial` · 45 · `GetColorModulation` | — | — | 73 | 696 | — | — | — | — | — |
| `IMaterial` · 47 · `FindVarFast` | — | — | — | 72 | — | — | — | — | — |
| `IMaterialSystem` · 2 · `QueryInterface` | 142 | 143 | 143 | 143 | 143 | 142 | 143 | 142 | 144 |
| `IMaterialSystem` · 7 · `SetAdapter` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 8 · `ModInit` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 9 · `ModShutdown` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 15 · `UpdateConfig` | 616 | 2230 | 1915 | 2047 | 2037 | 171 | 6742 | 762 | 1528 |
| `IMaterialSystem` · 16 · `OverrideConfig` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 17 · `GetCurrentConfigForVideoCard` | 2 | 431 | 327 | 331 | 458 | 2 | 3516 | 2 | 21 |
| `IMaterialSystem` · 20 · `GetCurrentAdapter` | 4 | 5 | 5 | 5 | 5 | 5 | 5 | 4 | 6 |
| `IMaterialSystem` · 21 · `GetDisplayAdapterInfo` | 2 | 3 | 3 | 3 | 3 | 3 | 3 | 2 | 4 |
| `IMaterialSystem` · 22 · `GetModeCount` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 23 · `GetModeInfo` | 40 | 40 | 40 | 40 | 40 | 40 | 40 | 40 | 40 |
| `IMaterialSystem` · 24 · `AddModeChangeCallBack` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 25 · `GetDisplayMode` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 26 · `SetMode` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 31 · `GetBackBufferDimensions` | — | — | 584 | 592 | 1856 | — | 19936 | — | — |
| `IMaterialSystem` · 32 · `GetBackBufferFormat` | 7 | 14 | 14 | 14 | 14 | 14 | 14 | 7 | 14 |
| `IMaterialSystem` · 36 · `SetView` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 37 · `BeginFrame` | 608 | 1861 | 1657 | 1788 | 1620 | 161 | 4082 | 754 | 1516 |
| `IMaterialSystem` · 38 · `EndFrame` | 608 | 1861 | 1657 | 1788 | 1620 | 161 | 4082 | 754 | 1516 |
| `IMaterialSystem` · 40 · `SwapBuffers` | 610 | 1863 | 1659 | 1790 | 1622 | 163 | 4084 | 756 | 1518 |
| `IMaterialSystem` · 42 · `ReleaseResources` | — | 1 | 1 | 1 | 1 | 1 | 1 | — | 1 |
| `IMaterialSystem` · 43 · `ReacquireResources` | — | 1 | 1 | 1 | 1 | 1 | 1 | — | 1 |
| `IMaterialSystem` · 44 · `AddReleaseFunc` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 46 · `AddRestoreFunc` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 48 · `ResetTempHWMemory` | — | 1 | 1 | 1 | 1 | 1 | 1 | — | 2 |
| `IMaterialSystem` · 56 · `SetMaterialProxyFactory` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 65 · `UncacheAllMaterials` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 66 · `UncacheUnusedMaterials` | — | 1 | 1 | 1 | 1 | — | 1 | — | — |
| `IMaterialSystem` · 67 · `CacheUsedMaterials` | 1 | 3 | 3 | 3 | 3 | 3 | 3 | 1 | 5 |
| `IMaterialSystem` · 69 · `ReloadMaterials` | — | 1 | 1 | 1 | 1 | — | 1 | — | 2 |
| `IMaterialSystem` · 70 · `CreateMaterial` | 3 | 3 | 3 | 3 | 3 | 3 | 3 | 3 | 3 |
| `IMaterialSystem` · 71 · `FindMaterial` | 21 | 3860 | 2505 | 5903 | 2539 | 3860 | 2505 | 21 | 6298 |
| `IMaterialSystem` · 79 · `FindTexture` | — | 84 | 27 | 40 | 28 | 84 | 27 | — | 111 |
| `IMaterialSystem` · 81 · `CreateProceduralTexture` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 82 · `BeginRenderTargetAllocation` | 1 | 2 | 2 | 2 | 2 | 2 | 2 | 1 | 2 |
| `IMaterialSystem` · 83 · `EndRenderTargetAllocation` | 1 | 2 | 2 | 2 | 2 | 2 | 2 | 1 | 2 |
| `IMaterialSystem` · 87 · `CreateNamedRenderTargetTextureEx2` | 9 | 18 | 18 | 18 | 18 | 18 | 18 | 9 | 18 |
| `IMaterialSystem` · 88 · `BeginLightmapAllocation` | — | 1 | 1 | 1 | 1 | 1 | 1 | — | 2 |
| `IMaterialSystem` · 89 · `EndLightmapAllocation` | — | 1 | 1 | 1 | 1 | 1 | 1 | — | 2 |
| `IMaterialSystem` · 90 · `AllocateLightmap` | — | 8830 | 5024 | 12299 | 5308 | 8830 | 5024 | — | 13854 |
| `IMaterialSystem` · 91 · `AllocateWhiteLightmap` | — | 2010 | 1265 | 402 | 264 | 2010 | 1265 | — | 3275 |
| `IMaterialSystem` · 92 · `UpdateLightmap` | — | 8830 | 5024 | 12299 | 5308 | — | 6107 | — | — |
| `IMaterialSystem` · 93 · `GetNumSortIDs` | — | 8 | 8 | 8 | 8 | 2 | 8 | — | 4 |
| `IMaterialSystem` · 94 · `GetSortInfo` | — | 1 | 1 | 1 | 1 | 1 | 1 | — | 2 |
| `IMaterialSystem` · 95 · `GetLightmapPageSize` | — | 53847 | 86937 | 40163 | 47762 | 12121 | 131521 | — | 19632 |
| `IMaterialSystem` · 98 · `GetRenderContext` | 1834 | 129985 | 95414 | 159671 | 115386 | 699 | 2588050 | 2272 | 4942 |
| `IMaterialSystem` · 100 · `BeginUpdateLightmaps` | — | 1067 | 742 | 745 | 1219 | — | 7948 | — | — |
| `IMaterialSystem` · 101 · `EndUpdateLightmaps` | — | 1067 | 742 | 745 | 1219 | — | 7948 | — | — |
| `IMaterialSystem` · 103 · `Unlock` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 109 · `RemoveModeChangeCallBack` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 110 · `FindProceduralMaterial` | 8 | 8 | 8 | 8 | 8 | 8 | 8 | 8 | 8 |
| `IMaterialSystem` · 112 · `AddTextureAlias` | 1 | 2 | 2 | 2 | 2 | 2 | 2 | 1 | 2 |
| `IMaterialSystem` · 113 · `RemoveTextureAlias` | 1 | 2 | 2 | 2 | 2 | 2 | 2 | 1 | 2 |
| `IMaterialSystem` · 120 · `AllowThreading` | 3 | 9 | 9 | 9 | 9 | 6 | 11 | 3 | 9 |
| `IMaterialSystem` · 122 · `SetRenderTargetFrameBufferSizeOverrides` | 1 | 2 | 2 | 2 | 2 | 2 | 2 | 1 | 2 |
| `IMaterialSystem` · 132 · `GetRenderBackend` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 133 · `SuspendTextureStreaming` | — | 1 | 1 | 1 | 1 | 1 | 1 | — | 2 |
| `IMaterialSystem` · 134 · `ResumeTextureStreaming` | — | 1 | 1 | 1 | 1 | 1 | 1 | — | 2 |
| `IMaterialSystemHardwareConfig` · 11 · `SupportsPixelShaders_2_0` | — | 51740 | 18612 | 79961 | 14469 | — | 98013 | — | — |
| `IMaterialSystemHardwareConfig` · 24 · `MaxNumLights` | 609 | 20950 | 8781 | 11217 | 20728 | 137 | 834696 | 755 | 209 |
| `IMaterialSystemHardwareConfig` · 32 · `GetDXSupportLevel` | 6 | 39119 | 21755 | 32394 | 33075 | 12599 | 819252 | 6 | 21084 |
| `IMaterialSystemHardwareConfig` · 33 · `GetShaderDLLName` | 1 | 2 | 2 | 2 | 2 | 2 | 2 | 1 | 3 |
| `IMaterialSystemHardwareConfig` · 34 · `ReadPixelsFromFrontBuffer` | 608 | 459 | 350 | 351 | 512 | 134 | 2754 | 754 | 103 |
| `IMaterialSystemHardwareConfig` · 41 · `SupportsColorOnSecondStream` | — | 17652 | 16282 | 23438 | 10673 | — | 54415 | — | — |
| `IMaterialSystemHardwareConfig` · 42 · `SupportsStaticPlusDynamicLighting` | — | 15848 | 9484 | 11667 | 8088 | — | 51744 | — | — |
| `IMaterialSystemHardwareConfig` · 54 · `GetHDRType` | 6 | 18 | 18 | 18 | 18 | 18 | 18 | 6 | 24 |
| `IMaterialSystemHardwareConfig` · 69 · `GetHDREnabled` | — | 1 | 1 | 1 | 1 | 1 | 1 | — | 2 |
| `IMaterialSystemHardwareConfig` · 70 · `SetHDREnabled` | — | 1 | 1 | 1 | 1 | 1 | 1 | — | 1 |
| `IMaterialVar` · 0 · `GetTextureValue` | — | — | — | 6 | — | — | — | — | — |
| `IMaterialVar` · 1 · `GetName` | — | 244513 | 135027 | 396039 | 151205 | 244513 | 135027 | — | 379540 |
| `IMaterialVar` · 3 · `SetFloatValue` | — | — | — | 6 | — | — | — | — | — |
| `IMaterialVar` · 4 · `SetIntValue` | — | — | — | 6 | — | — | — | — | — |
| `IMaterialVar` · 6 · `GetStringValue` | — | 294 | 426 | 278 | 263 | 294 | 426 | — | 720 |
| `IMaterialVar` · 14 · `SetTextureValue` | — | — | — | 6 | — | — | — | — | — |
| `IMaterialVar` · 17 · `IsDefined` | — | 291005 | 160165 | 466847 | 178286 | 291005 | 160165 | — | 451170 |
| `IMaterialVar` · 26 · `GetIntValueInternal` | — | — | — | 6 | — | — | — | — | — |
| `IMaterialVar` · 27 · `GetFloatValueInternal` | — | 28 | — | 29 | 14 | 332 | 748 | — | 28 |
| `IMesh` · 0 · `~IMesh` | — | 2455 | 2799 | 5616 | 1765 | 6 | 2799 | — | 30 |
| `IMesh` · 11 · `SetPrimitiveType` | 4 | 18912 | 15213 | 24355 | 32387 | 10 | 281382 | 4 | 34 |
| `IMesh` · 12 · `Draw(CPrimList*)` | — | 1338 | 926 | 924 | 408 | — | 6765 | — | — |
| `IMesh` · 13 · `Draw(firstIndex, indexCount)` | 4 | 26260 | 14492 | 22685 | 37429 | 4 | 315699 | 4 | 4 |
| `IMesh` · 18 · `LockMesh` | 4 | 18912 | 15213 | 24355 | 32387 | 10 | 281382 | 4 | 34 |
| `IMesh` · 20 · `ModifyEnd` | — | 86 | 338 | 76 | 38 | 86 | 338 | — | 424 |
| `IMesh` · 21 · `UnlockMesh` | 4 | 18912 | 15213 | 24355 | 32387 | 10 | 281382 | 4 | 34 |
| `IMesh` · 22 · `ModifyBeginEx` | — | 86 | 338 | 76 | 38 | 86 | 338 | — | 424 |
| `IStudioRender` · 2 · `QueryInterface` | 117 | 118 | 118 | 118 | 118 | 117 | 118 | 117 | 119 |
| `IStudioRender` · 5 · `BeginFrame` | 608 | 1861 | 1657 | 1788 | 1620 | 161 | 4082 | 754 | 1516 |
| `IStudioRender` · 6 · `EndFrame` | 608 | 1861 | 1657 | 1788 | 1620 | 161 | 4082 | 754 | 1516 |
| `IStudioRender` · 8 · `UpdateConfig` | 609 | 2578 | 2152 | 2285 | 2433 | 162 | 9381 | 755 | 1517 |
| `IStudioRender` · 14 · `GetNumAmbientLightSamples` | — | 2078 | 2852 | 4089 | 1166 | — | 3130 | — | — |
| `IStudioRender` · 15 · `GetAmbientLightDirections` | — | 2078 | 2852 | 4089 | 1166 | — | 3130 | — | — |
| `IStudioRender` · 16 · `SetAmbientLightColors(Vector)` | — | 29042 | 13952 | 18539 | 27566 | — | 674098 | — | — |
| `IStudioRender` · 18 · `SetLocalLights` | — | 24278 | 11920 | 16042 | 23658 | — | 637336 | — | — |
| `IStudioRender` · 19 · `SetViewState` | — | 22372 | 9356 | 14305 | 25391 | — | 804071 | — | — |
| `IStudioRender` · 20 · `LockFlexWeights` | — | 1277 | 389 | 568 | 3808 | — | 43763 | — | — |
| `IStudioRender` · 21 · `UnlockFlexWeights` | — | 1277 | 389 | 568 | 3808 | — | 43763 | — | — |
| `IStudioRender` · 22 · `LockBoneMatrices` | — | 41970 | 26686 | 22928 | 32244 | — | 1052415 | — | — |
| `IStudioRender` · 23 · `UnlockBoneMatrices` | — | 41970 | 26686 | 22928 | 32244 | — | 1052415 | — | — |
| `IStudioRender` · 27 · `SetColorModulation` | — | 26520 | 13262 | 15593 | 26326 | — | 810759 | — | — |
| `IStudioRender` · 28 · `SetAlphaModulation` | — | 26520 | 13262 | 15593 | 26326 | — | 810759 | — | — |
| `IStudioRender` · 29 · `DrawModel` | — | 17608 | 7324 | 11808 | 21483 | — | 767309 | — | — |
| `IStudioRender` · 30 · `DrawModelStaticProp` | — | 37555 | 21319 | 90664 | 18892 | — | 110827 | — | — |
| `IStudioRender` · 31 · `DrawStaticPropDecals` | — | — | — | — | — | — | 12832 | — | — |
| `IStudioRender` · 32 · `DrawStaticPropShadows` | — | — | 1330 | 3480 | 5960 | — | 26204 | — | — |
| `IStudioRender` · 33 · `ForcedMaterialOverride` | — | 1538 | 2106 | 2066 | 3504 | — | 46342 | — | — |
| `IStudioRender` · 34 · `CreateDecalList` | — | — | — | 2 | — | — | 23 | — | — |
| `IStudioRender` · 35 · `DestroyDecalList` | — | 2014 | 2439 | 4208 | 1220 | — | 2585 | — | — |
| `IStudioRender` · 36 · `AddDecal` | — | — | — | 3 | — | — | 248 | — | — |
| `IStudioRender` · 37 · `ComputeLighting` | — | 4223350 | 5847508 | 7655690 | 2601590 | — | 5847508 | — | — |
| `IStudioRender` · 39 · `AddShadow` | — | — | 3540 | 7855 | 14734 | — | 578555 | — | — |
| `IStudioRender` · 40 · `ClearAllShadows` | — | 26520 | 14980 | 19585 | 34032 | — | 852197 | — | — |
| `IStudioRender` · 44 · `GetMaterialList` | — | 3530 | 4080 | 6042 | 2741 | 2936 | 4074 | — | 7013 |
| `IStudioRender` · 45 · `GetMaterialListFromBodyAndSkin` | — | — | 1898 | — | — | — | — | — | — |
| `ITexture` · 5 · `GetNumAnimationFrames` | — | 26 | 27 | 24 | 23 | 26 | 27 | — | 30 |
| `ITexture` · 10 · `IncrementReferenceCount` | 11 | 104 | 47 | 60 | 48 | 104 | 47 | 11 | 131 |
| `ITexture` · 11 · `DecrementReferenceCount` | 9 | 102 | 45 | 58 | 46 | 102 | 45 | 9 | 129 |
| `ITexture` · 12 · `SetTextureRegenerator` | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| `ITexture` · 13 · `Download` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ITexture` · 15 · `IsError` | — | 84 | 27 | 40 | 28 | 84 | 27 | — | 111 |
| `IVTFTexture` · 18 · `RowSizeInBytes` | 3 | 6 | 6 | 6 | 6 | 5 | 6 | 3 | 7 |
| `IVTFTexture` · 20 · `Format` | 3 | 6 | 6 | 6 | 6 | 5 | 6 | 3 | 7 |
| `IVTFTexture` · 32 · `ComputeMipLevelDimensions` | 3 | 6 | 6 | 6 | 6 | 5 | 6 | 3 | 7 |
| `IVTFTexture` · 38 · `ImageData` | 3 | 6 | 6 | 6 | 6 | 5 | 6 | 3 | 7 |

### `vguimatsurface.dll`

| Interface · slot · method | menu | c1m1 | c1m2 | c1m3 | c1m4 | demo | survival | video | change |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `ICvar` · 5 · `AllocateDLLIdentifier` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 6 · `RegisterConCommand` | 9 | 9 | 9 | 9 | 9 | 9 | 9 | 9 | 9 |
| `ICvar` · 8 · `UnregisterConCommands` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 33 · `ProcessQueuedMaterialThreadConVarSets` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMatRenderContext` · 1 · `Release` | 20936 | 52053 | 52377 | 55706 | 60164 | 10381 | 331382 | 13155 | 46549 |
| `IMatRenderContext` · 2 · `BeginRender` | 20936 | 52053 | 52377 | 55706 | 60164 | 10381 | 331382 | 13155 | 46549 |
| `IMatRenderContext` · 3 · `EndRender` | 20936 | 52053 | 52377 | 55706 | 60164 | 10381 | 331382 | 13155 | 46549 |
| `IMatRenderContext` · 12 · `ClearBuffers` | 608 | 2577 | 2151 | 2284 | 2432 | 161 | 9380 | 754 | 1516 |
| `IMatRenderContext` · 20 · `MatrixMode` | 3744 | 15606 | 13050 | 13848 | 14736 | 1062 | 56424 | 4620 | 9192 |
| `IMatRenderContext` · 21 · `PushMatrix` | 1872 | 7803 | 6525 | 6924 | 7368 | 531 | 28212 | 2310 | 4596 |
| `IMatRenderContext` · 22 · `PopMatrix` | 1872 | 7803 | 6525 | 6924 | 7368 | 531 | 28212 | 2310 | 4596 |
| `IMatRenderContext` · 31 · `LoadIdentity` | 1872 | 7803 | 6525 | 6924 | 7368 | 531 | 28212 | 2310 | 4596 |
| `IMatRenderContext` · 32 · `Ortho` | 624 | 2601 | 2175 | 2308 | 2456 | 177 | 9404 | 770 | 1532 |
| `IMatRenderContext` · 37 · `Scale` | 624 | 2601 | 2175 | 2308 | 2456 | 177 | 9404 | 770 | 1532 |
| `IMatRenderContext` · 39 · `GetViewport` | 14137 | 28896 | 28052 | 29507 | 30612 | 10523 | 97841 | 13344 | 25429 |
| `IMatRenderContext` · 56 · `GetDynamicMesh` | 18461 | 42402 | 44208 | 47007 | 51189 | 9694 | 299101 | 10095 | 40442 |
| `IMatRenderContext` · 117 · `SetStencilEnable` | 1216 | 5154 | 4302 | 4568 | 4864 | 322 | 18760 | 1508 | 3032 |
| `IMatRenderContext` · 118 · `SetStencilFailOperation` | 608 | 2577 | 2151 | 2284 | 2432 | 161 | 9380 | 754 | 1516 |
| `IMatRenderContext` · 119 · `SetStencilZFailOperation` | 608 | 2577 | 2151 | 2284 | 2432 | 161 | 9380 | 754 | 1516 |
| `IMatRenderContext` · 120 · `SetStencilPassOperation` | 608 | 2577 | 2151 | 2284 | 2432 | 161 | 9380 | 754 | 1516 |
| `IMatRenderContext` · 121 · `SetStencilCompareFunction` | 608 | 2577 | 2151 | 2284 | 2432 | 161 | 9380 | 754 | 1516 |
| `IMatRenderContext` · 122 · `SetStencilReferenceValue` | 2525 | 7886 | 6961 | 7486 | 6975 | 732 | 19064 | 1909 | 6151 |
| `IMatRenderContext` · 123 · `SetStencilTestMask` | 608 | 2577 | 2151 | 2284 | 2432 | 161 | 9380 | 754 | 1516 |
| `IMatRenderContext` · 124 · `SetStencilWriteMask` | 608 | 2577 | 2151 | 2284 | 2432 | 161 | 9380 | 754 | 1516 |
| `IMaterial` · 0 · `GetName` | 125994 | 180252 | 180232 | 180232 | 180252 | 175304 | 180376 | 126014 | 175344 |
| `IMaterial` · 4 · `GetMappingWidth` | 802 | 934 | 934 | 934 | 934 | 918 | 938 | 802 | 928 |
| `IMaterial` · 5 · `GetMappingHeight` | 802 | 934 | 934 | 934 | 934 | 918 | 938 | 802 | 928 |
| `IMaterial` · 6 · `GetNumAnimationFrames` | 4 | 110 | 112 | 116 | 96 | 28 | 110 | 4 | 118 |
| `IMaterial` · 11 · `FindVar` | 16 | 16 | 16 | 16 | 16 | 16 | 16 | 16 | 16 |
| `IMaterial` · 12 · `IncrementReferenceCount` | 814 | 946 | 946 | 946 | 946 | 930 | 950 | 814 | 940 |
| `IMaterial` · 13 · `DecrementReferenceCount` | 834 | 966 | 966 | 966 | 966 | 950 | 970 | 834 | 960 |
| `IMaterial` · 37 · `Refresh` | 22 | 22 | 22 | 22 | 22 | 22 | 22 | 22 | 22 |
| `IMaterial` · 42 · `IsErrorMaterial` | 788 | 920 | 920 | 920 | 920 | 904 | 924 | 788 | 914 |
| `IMaterial` · 47 · `FindVarFast` | 4 | 110 | 112 | 116 | 96 | 28 | 110 | 4 | 118 |
| `IMaterial` · 50 · `DeleteIfUnreferenced` | 553 | 518 | 519 | 519 | 519 | 516 | 522 | 553 | 479 |
| `IMaterialSystem` · 70 · `CreateMaterial` | 10 | 10 | 10 | 10 | 10 | 10 | 10 | 10 | 10 |
| `IMaterialSystem` · 71 · `FindMaterial` | 394 | 460 | 460 | 460 | 460 | 452 | 462 | 394 | 457 |
| `IMaterialSystem` · 79 · `FindTexture` | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| `IMaterialSystem` · 81 · `CreateProceduralTexture` | 4 | 4 | 4 | 4 | 4 | 4 | 4 | 4 | 4 |
| `IMaterialSystem` · 98 · `GetRenderContext` | 33830 | 76476 | 76586 | 81106 | 86689 | 20555 | 415726 | 24963 | 68919 |
| `IMaterialSystem` · 110 · `FindProceduralMaterial` | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| `IMaterialVar` · 0 · `GetTextureValue` | 8 | 8 | 8 | 8 | 8 | 8 | 8 | 8 | 8 |
| `IMaterialVar` · 4 · `SetIntValue` | 2 | 55 | 56 | 58 | 48 | 14 | 55 | 2 | 59 |
| `IMesh` · 11 · `SetPrimitiveType` | 18461 | 42402 | 44208 | 47007 | 51189 | 9694 | 299101 | 10095 | 40442 |
| `IMesh` · 13 · `Draw(firstIndex, indexCount)` | 18461 | 42402 | 44208 | 47007 | 51189 | 9694 | 299101 | 10095 | 40442 |
| `IMesh` · 18 · `LockMesh` | 18461 | 42402 | 44208 | 47007 | 51189 | 9694 | 299101 | 10095 | 40442 |
| `IMesh` · 21 · `UnlockMesh` | 18461 | 42402 | 44208 | 47007 | 51189 | 9694 | 299101 | 10095 | 40442 |
| `ITexture` · 0 · `GetName` | 10 | 10 | 10 | 10 | 10 | 10 | 10 | 10 | 10 |
| `ITexture` · 5 · `GetNumAnimationFrames` | 2 | 55 | 56 | 58 | 48 | 14 | 55 | 2 | 59 |
| `ITexture` · 10 · `IncrementReferenceCount` | 10 | 10 | 10 | 10 | 10 | 10 | 10 | 10 | 10 |
| `ITexture` · 11 · `DecrementReferenceCount` | 12 | 12 | 12 | 12 | 12 | 12 | 12 | 12 | 12 |
| `ITexture` · 12 · `SetTextureRegenerator` | 12 | 12 | 12 | 12 | 12 | 12 | 12 | 12 | 12 |
| `ITexture` · 13 · `Download` | 344 | 496 | 497 | 497 | 501 | 422 | 546 | 349 | 469 |
| `ITexture` · 19 · `GetImageFormat` | 4 | 4 | 4 | 4 | 4 | 4 | 4 | 4 | 4 |
| `ITexture` · 25 · `DeleteIfUnreferenced` | 8 | 8 | 8 | 8 | 8 | 8 | 8 | 8 | 8 |
| `IVTFTexture` · 18 · `RowSizeInBytes` | 348 | 512 | 513 | 513 | 517 | 434 | 562 | 353 | 489 |
| `IVTFTexture` · 20 · `Format` | 696 | 1024 | 1026 | 1026 | 1034 | 868 | 1124 | 706 | 978 |
| `IVTFTexture` · 38 · `ImageData` | 348 | 512 | 513 | 513 | 517 | 434 | 562 | 353 | 489 |

### `datacache.dll`

| Interface · slot · method | menu | c1m1 | c1m2 | c1m3 | c1m4 | demo | survival | video | change |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `ICvar` · 5 · `AllocateDLLIdentifier` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 6 · `RegisterConCommand` | 16 | 16 | 16 | 16 | 16 | 16 | 16 | 16 | 16 |
| `ICvar` · 8 · `UnregisterConCommands` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 20 · `CallGlobalChangeCallbacks` | 3 | 3 | 3 | 3 | 3 | 3 | 3 | 3 | 3 |
| `ICvar` · 33 · `ProcessQueuedMaterialThreadConVarSets` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 44 · `AddReleaseFunc` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 45 · `RemoveReleaseFunc` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 46 · `AddRestoreFunc` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 47 · `RemoveRestoreFunc` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystemHardwareConfig` · 32 · `GetDXSupportLevel` | — | 1806 | 1911 | 1977 | 1599 | 618 | 1905 | — | 4308 |
| `IStudioRender` · 10 · `LoadModel` | — | 594 | 629 | 651 | 525 | — | 627 | — | 1420 |
| `IStudioRender` · 11 · `UnloadModel` | — | 594 | 629 | 651 | 525 | — | 627 | — | 1420 |

### `gameui.dll`

| Interface · slot · method | menu | c1m1 | c1m2 | c1m3 | c1m4 | demo | survival | video | change |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `ICvar` · 5 · `AllocateDLLIdentifier` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 6 · `RegisterConCommand` | 21 | 21 | 21 | 21 | 21 | 21 | 21 | 21 | 21 |
| `ICvar` · 8 · `UnregisterConCommands` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 13 · `FindVar` | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| `ICvar` · 21 · `InstallConsoleDisplayFunc` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 22 · `RemoveConsoleDisplayFunc` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 33 · `ProcessQueuedMaterialThreadConVarSets` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 17 · `GetCurrentConfigForVideoCard` | 612 | 1507 | 1414 | 1544 | 1218 | 165 | 1437 | 758 | 1520 |
| `IMaterialSystem` · 20 · `GetCurrentAdapter` | 612 | 1507 | 1414 | 1544 | 1218 | 165 | 1437 | 758 | 1520 |

### `gameui_mod.dll`

No instrumented calls recorded. Loaded in: menu, c1m1, c1m2, c1m3, c1m4, demo, survival, video, change.

### `video_services.dll`

| Interface · slot · method | menu | c1m1 | c1m2 | c1m3 | c1m4 | demo | survival | video | change |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `ICvar` · 5 · `AllocateDLLIdentifier` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 6 · `RegisterConCommand` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 8 · `UnregisterConCommands` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 33 · `ProcessQueuedMaterialThreadConVarSets` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |

### `client.dll`

| Interface · slot · method | menu | c1m1 | c1m2 | c1m3 | c1m4 | demo | survival | video | change |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `IColorCorrectionSystem` · 2 · `AddLookup` | — | 8 | 6 | 6 | 7 | 4 | 6 | — | 4 |
| `IColorCorrectionSystem` · 3 · `RemoveLookup` | — | 7 | 5 | 5 | 6 | 3 | 5 | — | 3 |
| `IColorCorrectionSystem` · 4 · `SetLookupWeight` | — | 2864 | 1482 | 1488 | 2842 | — | 15894 | — | — |
| `IColorCorrectionSystem` · 7 · `LockLookup` | — | 8 | 6 | 6 | 7 | 4 | 6 | — | 4 |
| `IColorCorrectionSystem` · 9 · `UnlockLookup` | — | 8 | 6 | 6 | 7 | 4 | 6 | — | 4 |
| `IColorCorrectionSystem` · 15 · `LoadLookup` | — | 8 | 6 | 6 | 7 | 4 | 6 | — | 4 |
| `IColorCorrectionSystem` · 23 · `ResetLookupWeights` | 608 | 459 | 350 | 351 | 512 | 134 | 2753 | 754 | 103 |
| `IColorCorrectionSystem` · 27 · `EnableColorCorrection` | — | 716 | 494 | 496 | 812 | — | 5298 | — | — |
| `ICvar` · 5 · `AllocateDLLIdentifier` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 6 · `RegisterConCommand` | 1991 | 1991 | 1991 | 1991 | 1991 | 1991 | 1991 | 1991 | 1991 |
| `ICvar` · 8 · `UnregisterConCommands` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 13 · `FindVar` | 127 | 215 | 222 | 222 | 222 | 177 | 228 | 128 | 179 |
| `ICvar` · 15 · `FindCommand` | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| `ICvar` · 18 · `InstallGlobalChangeCallback` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 19 · `RemoveGlobalChangeCallback` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 20 · `CallGlobalChangeCallbacks` | 24 | 27 | 27 | 27 | 27 | 25 | 27 | 24 | 25 |
| `ICvar` · 33 · `ProcessQueuedMaterialThreadConVarSets` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMatRenderContext` · 0 · `AddRef` | — | 3938 | 2790 | 2802 | 4698 | — | 31631 | — | — |
| `IMatRenderContext` · 1 · `Release` | 1824 | 39023 | 32124 | 30189 | 52966 | 423 | 537433 | 1665 | 331 |
| `IMatRenderContext` · 2 · `BeginRender` | 2432 | 37271 | 30944 | 28995 | 50994 | 557 | 521869 | 2419 | 434 |
| `IMatRenderContext` · 3 · `EndRender` | 2432 | 37271 | 30944 | 28995 | 50994 | 557 | 521869 | 2419 | 434 |
| `IMatRenderContext` · 4 · `Flush` | — | 358 | 247 | 248 | 406 | — | 2649 | — | — |
| `IMatRenderContext` · 6 · `SetRenderTarget` | — | 2505 | 2088 | 2105 | 3996 | — | 30997 | — | — |
| `IMatRenderContext` · 7 · `GetRenderTarget` | — | 1772 | 1315 | 1322 | 2430 | — | 18163 | — | — |
| `IMatRenderContext` · 8 · `GetRenderTargetDimensions` | 1 | 1056 | 678 | 681 | 1157 | 2 | 7884 | 1 | 2 |
| `IMatRenderContext` · 9 · `Bind` | 607 | 4708 | 1544 | 1251 | 1273 | 146 | 110705 | 754 | 116 |
| `IMatRenderContext` · 11 · `DepthRange` | — | 1782 | 1527 | 1534 | 2256 | — | 23213 | — | — |
| `IMatRenderContext` · 12 · `ClearBuffers` | — | 358 | 391 | 396 | 868 | — | 7631 | — | — |
| `IMatRenderContext` · 18 · `SetFrameBufferCopyTexture` | — | 1773 | 1169 | 1174 | 1966 | — | 13179 | — | — |
| `IMatRenderContext` · 19 · `GetFrameBufferCopyTexture` | — | 358 | 247 | 248 | 406 | — | 2649 | — | — |
| `IMatRenderContext` · 20 · `MatrixMode` | 2428 | 2496 | 1530 | 1216 | 2150 | 520 | 83650 | 3016 | 400 |
| `IMatRenderContext` · 21 · `PushMatrix` | 1214 | 1248 | 765 | 608 | 1075 | 260 | 40895 | 1508 | 200 |
| `IMatRenderContext` · 22 · `PopMatrix` | 1214 | 1248 | 765 | 608 | 1075 | 260 | 40895 | 1508 | 200 |
| `IMatRenderContext` · 24 · `LoadMatrix` | — | — | — | — | — | — | 930 | — | — |
| `IMatRenderContext` · 30 · `GetMatrix` | — | 2268 | 1482 | 1488 | 2436 | — | 16824 | — | — |
| `IMatRenderContext` · 31 · `LoadIdentity` | 1214 | 890 | 445 | 286 | 437 | 260 | 36684 | 1508 | 200 |
| `IMatRenderContext` · 38 · `Viewport` | — | 1074 | 1173 | 1188 | 2604 | — | 22893 | — | — |
| `IMatRenderContext` · 39 · `GetViewport` | 1215 | 2324 | 1689 | 1697 | 2810 | 262 | 18522 | 910 | 201 |
| `IMatRenderContext` · 40 · `CullMode` | — | — | 1168 | 1184 | 3712 | — | 39872 | — | — |
| `IMatRenderContext` · 41 · `SetHeightClipMode` | — | 2254 | 2454 | 2414 | 3852 | — | 46656 | — | — |
| `IMatRenderContext` · 43 · `FogMode` | — | 3674 | 3442 | 3406 | 5476 | — | 57252 | — | — |
| `IMatRenderContext` · 44 · `FogStart` | — | 1064 | 739 | 742 | 1216 | — | 7945 | — | — |
| `IMatRenderContext` · 45 · `FogEnd` | — | 1064 | 739 | 742 | 1216 | — | 7945 | — | — |
| `IMatRenderContext` · 47 · `GetFogMode` | — | 769 | 1053 | 1033 | 1752 | — | 23171 | — | — |
| `IMatRenderContext` · 49 · `FogColor3fv` | — | 1064 | 739 | 742 | 1216 | — | 7945 | — | — |
| `IMatRenderContext` · 52 · `GetFogColor` | — | 4 | — | — | — | — | — | — | — |
| `IMatRenderContext` · 56 · `GetDynamicMesh` | 9715 | 9802 | 3615 | 3231 | 3264 | 2092 | 168797 | 3082 | 1603 |
| `IMatRenderContext` · 72 · `ClearColor3ub` | — | — | 73 | 74 | 232 | — | 2492 | — | — |
| `IMatRenderContext` · 73 · `ClearColor4ub` | — | 362 | 391 | 396 | 868 | — | 7631 | — | — |
| `IMatRenderContext` · 77 · `ComputePixelWidthOfSphere` | — | 19066 | 5438 | 10744 | 1602 | — | 45652 | — | — |
| `IMatRenderContext` · 78 · `CreateOcclusionQueryObject` | — | 62 | 32 | 22 | 22 | 1 | 62 | — | 1 |
| `IMatRenderContext` · 79 · `DestroyOcclusionQueryObject` | — | 45 | 15 | 5 | 5 | 1 | 45 | — | 1 |
| `IMatRenderContext` · 80 · `BeginOcclusionQueryDrawing` | — | 4534 | 1325 | 1236 | 1326 | — | 64537 | — | — |
| `IMatRenderContext` · 81 · `EndOcclusionQueryDrawing` | — | 4534 | 1325 | 1236 | 1326 | — | 64537 | — | — |
| `IMatRenderContext` · 82 · `OcclusionQuery_GetNumPixelsRendered` | — | 4307 | 1248 | 1233 | 1323 | — | 64378 | — | — |
| `IMatRenderContext` · 85 · `GetHeightClipMode` | — | 769 | 980 | 959 | 1520 | — | 20679 | — | — |
| `IMatRenderContext` · 86 · `ComputePixelDiameterOfSphere` | — | 7012 | 4438 | 988 | 920 | — | 83236 | — | — |
| `IMatRenderContext` · 87 · `EnableUserClipTransformOverride` | — | — | — | — | — | — | 930 | — | — |
| `IMatRenderContext` · 88 · `UserClipTransform` | — | — | — | — | — | — | 465 | — | — |
| `IMatRenderContext` · 90 · `ResetOcclusionQueryObject` | — | 38 | 1400 | — | — | — | 192 | — | — |
| `IMatRenderContext` · 103 · `DrawScreenSpaceRectangle` | — | 12448 | 8881 | 8927 | 15406 | — | 107465 | — | — |
| `IMatRenderContext` · 105 · `PushRenderTargetAndViewport` | — | 358 | 247 | 248 | 406 | — | 2649 | — | — |
| `IMatRenderContext` · 106 · `PushRenderTargetAndViewport` | — | 358 | 320 | 322 | 638 | — | 5141 | — | — |
| `IMatRenderContext` · 108 · `PushRenderTargetAndViewport` | — | 358 | 463 | 470 | 1099 | — | 10122 | — | — |
| `IMatRenderContext` · 109 · `PopRenderTargetAndViewport` | — | 1074 | 1030 | 1040 | 2143 | — | 17912 | — | — |
| `IMatRenderContext` · 111 · `CopyRenderTargetToTextureEx` | — | 1416 | 923 | 927 | 1561 | — | 10531 | — | — |
| `IMatRenderContext` · 114 · `SetFloatRenderingParameter` | 608 | 6187 | 4302 | 4319 | 7008 | 134 | 45137 | 754 | 103 |
| `IMatRenderContext` · 115 · `SetIntRenderingParameter` | — | 12254 | 8906 | 9164 | 16536 | — | 297233 | — | — |
| `IMatRenderContext` · 116 · `SetVectorRenderingParameter` | — | 358 | 247 | 248 | 406 | — | 2649 | — | — |
| `IMatRenderContext` · 117 · `SetStencilEnable` | — | — | 872 | 888 | 2780 | — | 29900 | — | — |
| `IMatRenderContext` · 118 · `SetStencilFailOperation` | — | — | 872 | 888 | 2780 | — | 29900 | — | — |
| `IMatRenderContext` · 119 · `SetStencilZFailOperation` | — | — | 872 | 888 | 2780 | — | 29900 | — | — |
| `IMatRenderContext` · 120 · `SetStencilPassOperation` | — | — | 872 | 888 | 2780 | — | 29900 | — | — |
| `IMatRenderContext` · 121 · `SetStencilCompareFunction` | — | — | 872 | 888 | 2780 | — | 29900 | — | — |
| `IMatRenderContext` · 122 · `SetStencilReferenceValue` | — | — | 872 | 888 | 2780 | — | 29900 | — | — |
| `IMatRenderContext` · 123 · `SetStencilTestMask` | — | — | 872 | 888 | 2780 | — | 29900 | — | — |
| `IMatRenderContext` · 124 · `SetStencilWriteMask` | — | — | 872 | 888 | 2780 | — | 29900 | — | — |
| `IMatRenderContext` · 126 · `SetRenderTargetEx` | — | 2505 | 2088 | 2105 | 3996 | — | 30997 | — | — |
| `IMatRenderContext` · 127 · `PushCustomClipPlane` | — | — | 292 | 296 | 924 | — | 9968 | — | — |
| `IMatRenderContext` · 128 · `PopCustomClipPlane` | — | — | 292 | 296 | 924 | — | 9968 | — | — |
| `IMatRenderContext` · 130 · `GetMaxVerticesToRender` | — | 3882 | 934 | 144 | 231 | — | 99330 | — | — |
| `IMatRenderContext` · 131 · `GetMaxIndicesToRender` | — | 3882 | 934 | 144 | 231 | — | 99330 | — | — |
| `IMatRenderContext` · 138 · `EnableClipping` | — | 2970 | 2948 | 2414 | 3852 | — | 51954 | — | — |
| `IMatRenderContext` · 140 · `BeginPIXEvent` | — | 13516 | 10184 | 10207 | 17961 | — | 135366 | — | — |
| `IMatRenderContext` · 141 · `EndPIXEvent` | — | 13516 | 10184 | 10207 | 17961 | — | 135366 | — | — |
| `IMatRenderContext` · 147 · `GetCallQueue` | — | 2192 | 2036 | 244 | 403 | — | 33756 | — | — |
| `IMatRenderContext` · 148 · `GetWorldSpaceCameraPosition` | — | 5634 | 687 | 1213 | 1155 | — | 200360 | — | — |
| `IMatRenderContext` · 149 · `GetWorldSpaceCameraVectors` | — | 712 | 494 | 521 | 812 | — | 12899 | — | — |
| `IMatRenderContext` · 150 · `ResetToneMappingScale` | — | 717 | 495 | 497 | 813 | 1 | 5299 | — | 1 |
| `IMatRenderContext` · 154 · `GetToneMappingScaleLinear` | — | 4 | — | — | — | — | — | — | — |
| `IMatRenderContext` · 155 · `SetShadowDepthBiasFactors` | — | — | 73 | 74 | 232 | — | 2492 | — | — |
| `IMatRenderContext` · 158 · `SetScissorRect` | 1216 | 198 | 490 | 498 | 1132 | 264 | 10168 | 312 | 202 |
| `IMatRenderContext` · 167 · `FogMaxDensity` | — | 1064 | 739 | 742 | 1216 | — | 7945 | — | — |
| `IMatRenderContext` · 171 · `EnableColorCorrection` | — | 716 | 494 | 496 | 812 | — | 5298 | — | — |
| `IMatRenderContext` · 172 · `AddLookup` | — | 8 | 6 | 6 | 7 | 4 | 6 | — | 4 |
| `IMatRenderContext` · 173 · `RemoveLookup` | — | 7 | 5 | 5 | 6 | 3 | 5 | — | 3 |
| `IMatRenderContext` · 174 · `LockLookup` | — | 8 | 6 | 6 | 7 | 4 | 6 | — | 4 |
| `IMatRenderContext` · 175 · `LoadLookup` | — | 8 | 6 | 6 | 7 | 4 | 6 | — | 4 |
| `IMatRenderContext` · 176 · `UnlockLookup` | — | 8 | 6 | 6 | 7 | 4 | 6 | — | 4 |
| `IMatRenderContext` · 177 · `SetLookupWeight` | — | 2864 | 1482 | 1488 | 2842 | — | 15894 | — | — |
| `IMatRenderContext` · 178 · `ResetLookupWeights` | 608 | 459 | 350 | 351 | 512 | 134 | 2753 | 754 | 103 |
| `IMatRenderContext` · 180 · `SetFullScreenDepthTextureValidityFlag` | — | 712 | 494 | 496 | 812 | — | 5298 | — | — |
| `IMatRenderContext` · 197 · `FogRadial` | — | 1064 | 739 | 742 | 1216 | — | 7945 | — | — |
| `IMaterial` · 0 · `GetName` | 1070 | 6629 | 6670 | 6576 | 6406 | 5721 | 7256 | 1070 | 12520 |
| `IMaterial` · 4 · `GetMappingWidth` | 18216 | 3302 | 3506 | 3346 | 3428 | 4260 | 3584 | 4656 | 3506 |
| `IMaterial` · 5 · `GetMappingHeight` | 18216 | 3196 | 3322 | 3152 | 3240 | 4072 | 3562 | 4656 | 3162 |
| `IMaterial` · 6 · `GetNumAnimationFrames` | — | 52 | 54 | 48 | 46 | 52 | 54 | — | 60 |
| `IMaterial` · 7 · `InMaterialPage` | — | 32 | 32 | 32 | 32 | 32 | 32 | — | 32 |
| `IMaterial` · 10 · `GetMaterialPage` | — | 32 | 32 | 32 | 32 | 32 | 32 | — | 32 |
| `IMaterial` · 11 · `FindVar` | 204 | 317568 | 62371 | 62366 | 112432 | 6566 | 641589 | 204 | 19070 |
| `IMaterial` · 12 · `IncrementReferenceCount` | 3344 | 13188 | 13242 | 12914 | 12960 | 12867 | 13424 | 3344 | 16337 |
| `IMaterial` · 13 · `DecrementReferenceCount` | 3370 | 13274 | 13340 | 13016 | 13062 | 12945 | 13522 | 3370 | 16413 |
| `IMaterial` · 17 · `IsTranslucent` | — | 117275 | 21549 | 1151 | 6608 | 1 | 236511 | — | 1 |
| `IMaterial` · 18 · `IsAlphaTested` | — | 342480 | 228052 | 226688 | 417464 | — | 2616022 | — | — |
| `IMaterial` · 20 · `GetVertexFormat` | — | 3262 | 442 | 14 | — | — | 35108 | — | — |
| `IMaterial` · 21 · `HasProxy` | — | 231984 | 496 | — | 12144 | — | 5950 | — | — |
| `IMaterial` · 24 · `NeedsPowerOfTwoFrameBufferTexture` | — | 854 | 102 | 114 | 4 | — | 14866 | — | — |
| `IMaterial` · 25 · `NeedsFullFrameBufferTexture` | — | 854 | 102 | 114 | 4 | — | 14866 | — | — |
| `IMaterial` · 28 · `ColorModulate` | 1 | 7 | 7 | 7 | 7 | 3 | 7 | 1 | 5 |
| `IMaterial` · 30 · `GetMaterialVarFlag` | — | 458065 | 187009 | 225464 | 423168 | — | 2171244 | — | — |
| `IMaterial` · 33 · `IsTwoSided` | — | 232782 | 1362 | 1020 | 12856 | — | 7744 | — | — |
| `IMaterial` · 37 · `Refresh` | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| `IMaterial` · 42 · `IsErrorMaterial` | 4093 | 20381 | 20127 | 19804 | 20667 | 17026 | 34892 | 4093 | 25868 |
| `IMaterial` · 44 · `GetAlphaModulation` | — | 4 | 11 | 357 | 7 | — | 13 | — | — |
| `IMaterial` · 47 · `FindVarFast` | 662 | 142892 | 95980 | 98334 | 157178 | 1444 | 1200942 | 662 | 1460 |
| `IMaterial` · 48 · `SetShaderAndParams` | 114 | 591 | 551 | 546 | 545 | 455 | 589 | 114 | 812 |
| `IMaterial` · 49 · `GetShaderName` | — | 250912 | 3690 | 458 | 12606 | — | 455172 | — | — |
| `IMaterial` · 51 · `IsSpriteCard` | — | 6026 | 586 | 402 | 462 | — | 333672 | — | — |
| `IMaterialSystem` · 2 · `QueryInterface` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 14 · `GetHardwareConfig` | 890 | 5744 | 3422 | 3078 | 2714 | 1929 | 96281 | 1036 | 3737 |
| `IMaterialSystem` · 17 · `GetCurrentConfigForVideoCard` | 611 | 103 | 105 | 105 | 108 | 136 | 106 | 757 | 105 |
| `IMaterialSystem` · 20 · `GetCurrentAdapter` | 2 | 4 | 4 | 4 | 4 | 4 | 4 | 2 | 4 |
| `IMaterialSystem` · 21 · `GetDisplayAdapterInfo` | 2 | 4 | 4 | 4 | 4 | 4 | 4 | 2 | 4 |
| `IMaterialSystem` · 24 · `AddModeChangeCallBack` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 31 · `GetBackBufferDimensions` | 118 | 3438 | 3390 | 3354 | 5424 | 122 | 57217 | 118 | 122 |
| `IMaterialSystem` · 32 · `GetBackBufferFormat` | 1 | 2 | 2 | 2 | 2 | 2 | 2 | 1 | 2 |
| `IMaterialSystem` · 44 · `AddReleaseFunc` | 1 | 3 | 3 | 3 | 3 | 2 | 3 | 1 | 2 |
| `IMaterialSystem` · 45 · `RemoveReleaseFunc` | 1 | 2 | 2 | 2 | 2 | 2 | 2 | 1 | 2 |
| `IMaterialSystem` · 46 · `AddRestoreFunc` | 1 | 2 | 2 | 2 | 2 | 2 | 2 | 1 | 2 |
| `IMaterialSystem` · 47 · `RemoveRestoreFunc` | 1 | 2 | 2 | 2 | 2 | 2 | 2 | 1 | 2 |
| `IMaterialSystem` · 55 · `GetMaterialProxyFactory` | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| `IMaterialSystem` · 56 · `SetMaterialProxyFactory` | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| `IMaterialSystem` · 66 · `UncacheUnusedMaterials` | 1 | 2 | 2 | 2 | 2 | 1 | 2 | 1 | 1 |
| `IMaterialSystem` · 67 · `CacheUsedMaterials` | — | 2 | 2 | 2 | 2 | 1 | 2 | — | 1 |
| `IMaterialSystem` · 70 · `CreateMaterial` | 45 | 93 | 99 | 99 | 99 | 87 | 99 | 45 | 86 |
| `IMaterialSystem` · 71 · `FindMaterial` | 1501 | 5519 | 5533 | 5355 | 5409 | 5434 | 5847 | 1501 | 6306 |
| `IMaterialSystem` · 73 · `FirstMaterial` | 1 | 3 | 3 | 3 | 3 | 2 | 3 | 1 | 4 |
| `IMaterialSystem` · 74 · `NextMaterial` | 395 | 3501 | 3511 | 3502 | 3415 | 2210 | 3502 | 395 | 5690 |
| `IMaterialSystem` · 75 · `InvalidMaterial` | 396 | 3504 | 3514 | 3505 | 3418 | 2212 | 3505 | 396 | 5694 |
| `IMaterialSystem` · 76 · `GetMaterial` | 395 | 3501 | 3511 | 3502 | 3415 | 2210 | 3502 | 395 | 5690 |
| `IMaterialSystem` · 79 · `FindTexture` | 2 | 2198 | 1777 | 1791 | 3369 | 68 | 25865 | 2 | 132 |
| `IMaterialSystem` · 81 · `CreateProceduralTexture` | 4 | 4 | 4 | 4 | 4 | 7 | 4 | 4 | 4 |
| `IMaterialSystem` · 82 · `BeginRenderTargetAllocation` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 83 · `EndRenderTargetAllocation` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 85 · `CreateNamedRenderTargetTextureEx` | 13 | 14 | 14 | 14 | 14 | 13 | 14 | 13 | 13 |
| `IMaterialSystem` · 87 · `CreateNamedRenderTargetTextureEx2` | 27 | 54 | 54 | 54 | 54 | 54 | 54 | 27 | 54 |
| `IMaterialSystem` · 98 · `GetRenderContext` | 2432 | 39463 | 32984 | 29243 | 51400 | 557 | 555631 | 2419 | 434 |
| `IMaterialSystem` · 99 · `SupportsShadowDepthTextures` | 1 | 1071 | 742 | 745 | 1219 | 1 | 7948 | 1 | 1 |
| `IMaterialSystem` · 102 · `Lock` | 1 | 54 | 38 | 40 | 29 | 26 | 63 | 1 | 29 |
| `IMaterialSystem` · 103 · `Unlock` | 1 | 54 | 38 | 40 | 29 | 26 | 63 | 1 | 29 |
| `IMaterialSystem` · 104 · `GetShadowDepthTextureFormat` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 110 · `FindProceduralMaterial` | — | 235 | 244 | 216 | 207 | 234 | 244 | — | 270 |
| `IMaterialSystem` · 111 · `GetNullTextureFormat` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystemHardwareConfig` · 32 · `GetDXSupportLevel` | 893 | 7897 | 4982 | 4645 | 5387 | 1934 | 114672 | 1039 | 3742 |
| `IMaterialSystemHardwareConfig` · 33 · `GetShaderDLLName` | 294 | 1963 | 1970 | 1948 | 1902 | 1816 | 2017 | 294 | 3550 |
| `IMaterialSystemHardwareConfig` · 44 · `GetMaxDXSupportLevel` | 1 | 2 | 2 | 2 | 2 | 2 | 2 | 1 | 2 |
| `IMaterialSystemHardwareConfig` · 48 · `CanDoSRGBReadFromRTs` | — | 358 | 247 | 248 | 406 | — | 2649 | — | — |
| `IMaterialSystemHardwareConfig` · 54 · `GetHDRType` | — | 5096 | 3585 | 3603 | 5944 | 3 | 40419 | — | 106 |
| `IMaterialSystemHardwareConfig` · 56 · `SupportsPixelShaders_2_b` | — | 358 | 247 | 248 | 406 | — | 2649 | — | — |
| `IMaterialSystemHardwareConfig` · 63 · `UsesSRGBCorrectBlending` | — | 1 | 74 | 75 | 233 | — | 2493 | — | — |
| `IMaterialSystemHardwareConfig` · 69 · `GetHDREnabled` | — | 1 | 74 | 75 | 233 | — | 2493 | — | — |
| `IMaterialVar` · 0 · `GetTextureValue` | — | 165 | 46 | 52 | 18 | — | 2269 | — | — |
| `IMaterialVar` · 3 · `SetFloatValue` | — | 14082 | 23103 | 12676 | 14108 | — | 275332 | — | — |
| `IMaterialVar` · 4 · `SetIntValue` | — | 32917 | 51880 | 74477 | 48275 | — | 1429889 | — | — |
| `IMaterialVar` · 9 · `SetVecValue(float, float, float, float)` | — | 3092 | 18648 | 23714 | 12243 | — | 48613 | — | — |
| `IMaterialVar` · 10 · `SetVecValue(float, float, float)` | — | 12368 | 74304 | 94560 | 48048 | — | 189518 | — | — |
| `IMaterialVar` · 11 · `SetVecValue(float, float)` | — | 3092 | 18576 | 23640 | 12012 | — | 46122 | — | — |
| `IMaterialVar` · 12 · `SetVecValue(float*, int)` | — | 56818 | 39009 | 39168 | 64298 | — | 2479995 | — | — |
| `IMaterialVar` · 14 · `SetTextureValue` | — | 28516 | 19642 | 19724 | 32688 | — | 216640 | — | — |
| `IMaterialVar` · 17 · `IsDefined` | 1 | 872 | 515 | 518 | 814 | 1 | 7542 | 1 | 1 |
| `IMaterialVar` · 19 · `SetMatrixValue` | — | — | — | 146 | — | — | — | — | — |
| `IMaterialVar` · 24 · `GetOwningMaterial` | — | 358 | 247 | 248 | 406 | — | 2649 | — | — |
| `IMaterialVar` · 26 · `GetIntValueInternal` | 4 | 2680 | 10278 | 12814 | 7104 | 420 | 198036 | 4 | 1273 |
| `IMaterialVar` · 27 · `GetFloatValueInternal` | 1 | 3853 | 21862 | 794 | 2623 | 135 | 13751 | 1 | 418 |
| `IMaterialVar` · 28 · `GetVecValueInternal` | — | 16 | 18 | 16 | 15 | 14 | 18 | — | 18 |
| `IMesh` · 11 · `SetPrimitiveType` | 9715 | 9802 | 3615 | 3231 | 3264 | 2092 | 168797 | 3082 | 1603 |
| `IMesh` · 13 · `Draw(firstIndex, indexCount)` | 9715 | 9802 | 3615 | 3231 | 3264 | 2092 | 168797 | 3082 | 1603 |
| `IMesh` · 18 · `LockMesh` | 9715 | 9802 | 3615 | 3231 | 3264 | 2092 | 168797 | 3082 | 1603 |
| `IMesh` · 21 · `UnlockMesh` | 9715 | 9802 | 3615 | 3231 | 3264 | 2092 | 168797 | 3082 | 1603 |
| `IStudioRender` · 13 · `SetEyeViewTarget` | — | 1277 | 97 | 272 | 2884 | — | 33795 | — | — |
| `IStudioRender` · 19 · `SetViewState` | — | — | 144 | 148 | 462 | — | 4982 | — | — |
| `IStudioRender` · 27 · `SetColorModulation` | — | — | 144 | 148 | 462 | — | 4982 | — | — |
| `IStudioRender` · 28 · `SetAlphaModulation` | — | — | 144 | 148 | 462 | — | 4982 | — | — |
| `IStudioRender` · 29 · `DrawModel` | — | — | 144 | 148 | 462 | — | 4982 | — | — |
| `IStudioRender` · 33 · `ForcedMaterialOverride` | — | 348 | 638 | 644 | 1274 | — | 10280 | — | — |
| `IStudioRender` · 44 · `GetMaterialList` | — | 501 | 637 | 469 | 295 | — | 852 | — | — |
| `IStudioRender` · 45 · `GetMaterialListFromBodyAndSkin` | — | 41475 | 63394 | 3144 | 1668 | — | 739938 | — | — |
| `ITexture` · 0 · `GetName` | — | 164 | 118 | 125 | 249 | — | 4760 | — | — |
| `ITexture` · 3 · `GetActualWidth` | 4 | 33646 | 23804 | 23916 | 40346 | 6 | 273778 | 4 | 4 |
| `ITexture` · 4 · `GetActualHeight` | 3 | 33645 | 23730 | 23841 | 40113 | 5 | 271285 | 3 | 3 |
| `ITexture` · 5 · `GetNumAnimationFrames` | — | 26 | 27 | 24 | 23 | 26 | 27 | — | 30 |
| `ITexture` · 9 · `GetResourceData` | — | 19 | 11 | 14 | 1 | — | 32 | — | — |
| `ITexture` · 10 · `IncrementReferenceCount` | 41 | 137 | 212 | 213 | 371 | 134 | 2631 | 41 | 198 |
| `ITexture` · 11 · `DecrementReferenceCount` | 30 | 123 | 198 | 199 | 357 | 125 | 2617 | 30 | 186 |
| `ITexture` · 12 · `SetTextureRegenerator` | 8 | 8 | 8 | 8 | 8 | 14 | 8 | 8 | 8 |
| `ITexture` · 13 · `Download` | 738 | 128 | 129 | 129 | 133 | 163 | 132 | 189 | 127 |
| `ITexture` · 15 · `IsError` | 2 | 578 | 333 | 335 | 473 | 67 | 4958 | 2 | 131 |
| `ITexture` · 25 · `DeleteIfUnreferenced` | 4 | 4 | 4 | 4 | 4 | 7 | 4 | 4 | 4 |
| `IVTFTexture` · 15 · `Height` | 738 | 129 | 132 | 132 | 135 | 165 | 135 | 189 | 135 |
| `IVTFTexture` · 18 · `RowSizeInBytes` | 738 | 129 | 132 | 132 | 135 | 165 | 135 | 189 | 135 |
| `IVTFTexture` · 38 · `ImageData` | 738 | 129 | 132 | 132 | 135 | 165 | 135 | 189 | 135 |

### `server.dll`

| Interface · slot · method | menu | c1m1 | c1m2 | c1m3 | c1m4 | demo | survival | video | change |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `ICvar` · 5 · `AllocateDLLIdentifier` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 6 · `RegisterConCommand` | 2388 | 2388 | 2388 | 2388 | 2388 | 2388 | 2388 | 2388 | 2388 |
| `ICvar` · 7 · `UnregisterConCommand` | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| `ICvar` · 8 · `UnregisterConCommands` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 9 · `GetCommandLineValue` | 2388 | 2388 | 2388 | 2388 | 2388 | 2388 | 2388 | 2388 | 2388 |
| `ICvar` · 13 · `FindVar` | 26 | 101 | 67 | 62 | 64 | 26 | 93 | 26 | 100 |
| `ICvar` · 15 · `FindCommand` | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| `ICvar` · 18 · `InstallGlobalChangeCallback` | — | 1 | 1 | 1 | 1 | — | 1 | — | 2 |
| `ICvar` · 19 · `RemoveGlobalChangeCallback` | 1 | 2 | 2 | 2 | 2 | 2 | 2 | 1 | 3 |
| `ICvar` · 20 · `CallGlobalChangeCallbacks` | 466 | 493 | 493 | 493 | 493 | 467 | 495 | 466 | 515 |
| `ICvar` · 33 · `ProcessQueuedMaterialThreadConVarSets` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterial` · 12 · `IncrementReferenceCount` | — | 2980 | 2980 | 2980 | 2980 | — | 2980 | — | 5960 |
| `IMaterial` · 13 · `DecrementReferenceCount` | — | 2980 | 2980 | 2980 | 2980 | — | 2980 | — | 5960 |
| `IMaterial` · 42 · `IsErrorMaterial` | — | 2980 | 2980 | 2980 | 2980 | — | 2980 | — | 5960 |
| `IMaterialSystem` · 2 · `QueryInterface` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 70 · `CreateMaterial` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 71 · `FindMaterial` | — | 1490 | 1490 | 1490 | 1490 | — | 1490 | — | 2980 |
| `IMaterialSystem` · 102 · `Lock` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystem` · 103 · `Unlock` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystemHardwareConfig` · 32 · `GetDXSupportLevel` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |

### `game_shader_generic_l4d2.dll`

| Interface · slot · method | menu | c1m1 | c1m2 | c1m3 | c1m4 | demo | survival | video | change |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `IColorCorrectionSystem` · 28 · `GetCurrentColorCorrection` | — | 358 | 247 | 248 | 406 | — | 2649 | — | — |
| `ICvar` · 5 · `AllocateDLLIdentifier` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 6 · `RegisterConCommand` | 19 | 19 | 19 | 19 | 19 | 19 | 19 | 19 | 19 |
| `ICvar` · 8 · `UnregisterConCommands` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 9 · `GetCommandLineValue` | 19 | 19 | 19 | 19 | 19 | 19 | 19 | 19 | 19 |
| `ICvar` · 13 · `FindVar` | 4 | 8 | 8 | 8 | 8 | 4 | 8 | 4 | 4 |
| `ICvar` · 33 · `ProcessQueuedMaterialThreadConVarSets` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystemHardwareConfig` · 10 · `SupportsStaticControlFlow` | 24 | 72 | 72 | 72 | 72 | 56 | 72 | 24 | 88 |
| `IMaterialSystemHardwareConfig` · 18 · `SupportsCubeMaps` | 2 | 11 | 7 | 9 | 9 | 10 | 7 | 2 | 19 |
| `IMaterialSystemHardwareConfig` · 32 · `GetDXSupportLevel` | 357 | 5323 | 4649 | 3812 | 4848 | 1668 | 28182 | 358 | 3217 |
| `IMaterialSystemHardwareConfig` · 33 · `GetShaderDLLName` | 22 | 2473 | 1989 | 2020 | 2634 | 979 | 11587 | 22 | 2160 |
| `IMaterialSystemHardwareConfig` · 50 · `IsAAEnabled` | — | 1558 | 641 | — | — | — | 2649 | — | — |
| `IMaterialSystemHardwareConfig` · 54 · `GetHDRType` | 27927 | 51155 | 54002 | 55410 | 59711 | 15390 | 332705 | 13380 | 49619 |
| `IMaterialSystemHardwareConfig` · 56 · `SupportsPixelShaders_2_b` | 24 | 64 | 88 | 64 | 64 | 48 | 88 | 24 | 88 |
| `IMaterialSystemHardwareConfig` · 62 · `NeedsShaderSRGBConversion` | 24 | 64 | 88 | 64 | 64 | 48 | 88 | 24 | 88 |
| `IMaterialSystemHardwareConfig` · 63 · `UsesSRGBCorrectBlending` | 55802 | 102885 | 108753 | 110798 | 119220 | 30568 | 678324 | 26708 | 98864 |
| `IMaterialSystemHardwareConfig` · 65 · `HasFastVertexTextures` | 31645 | 63270 | 66462 | 67527 | 71205 | 24668 | 335532 | 17106 | 65408 |
| `IMaterialSystemHardwareConfig` · 71 · `SupportsBorderColor` | 327 | 1120 | 1106 | 1146 | 1145 | 952 | 1106 | 328 | 1782 |
| `IMaterialVar` · 0 · `GetTextureValue` | 22036 | 54064 | 54408 | 54639 | 60148 | 12908 | 369366 | 9940 | 47151 |
| `IMaterialVar` · 3 · `SetFloatValue` | 2191 | 15339 | 15458 | 15115 | 14320 | 13968 | 15451 | 2197 | 29695 |
| `IMaterialVar` · 4 · `SetIntValue` | 7195 | 37959 | 37866 | 37427 | 36859 | 31570 | 37728 | 7211 | 62428 |
| `IMaterialVar` · 5 · `SetStringValue` | 334 | 1868 | 1823 | 1836 | 1818 | 1653 | 1813 | 335 | 3353 |
| `IMaterialVar` · 6 · `GetStringValue` | — | 118 | 58 | 172 | 180 | 118 | 58 | — | 176 |
| `IMaterialVar` · 10 · `SetVecValue(float, float, float)` | 383 | 6288 | 5895 | 5895 | 5842 | 5747 | 5807 | 384 | 12517 |
| `IMaterialVar` · 11 · `SetVecValue(float, float)` | 3 | 6 | 6 | 6 | 6 | 5 | 6 | 3 | 8 |
| `IMaterialVar` · 13 · `GetLinearVecValue` | — | — | — | — | — | — | 4311 | — | — |
| `IMaterialVar` · 17 · `IsDefined` | 7402 | 58612 | 57079 | 56951 | 55882 | 52802 | 56675 | 7423 | 111598 |
| `IMaterialVar` · 18 · `SetUndefined` | — | 88 | 37 | 97 | 120 | 88 | 37 | — | 134 |
| `IMaterialVar` · 19 · `SetMatrixValue` | 12 | 50 | 50 | 50 | 49 | 37 | 52 | 12 | 63 |
| `IMaterialVar` · 20 · `GetMatrixValue` | 27901 | 49934 | 53094 | 54463 | 58133 | 15284 | 322172 | 13354 | 49432 |
| `IShaderInit` · 0 · `LoadTexture` | 626 | 2169 | 2158 | 2105 | 2104 | 1804 | 2158 | 628 | 3593 |
| `IShaderInit` · 1 · `LoadBumpMap` | — | 102 | 82 | 81 | 81 | 101 | 82 | — | 203 |
| `IShaderInit` · 2 · `LoadCubeMap` | 2 | 11 | 7 | 9 | 9 | 10 | 7 | 2 | 19 |
| `IShaderSystem` · 0 · `GetShaderAPITextureBindHandle` | 21462 | 42070 | 45357 | 46324 | 50227 | 11354 | 309847 | 8762 | 41505 |
| `IShaderSystem` · 2 · `BindTexture(one sampler)` | — | 5626 | 3299 | 2038 | 3766 | — | 39278 | — | — |
| `IShaderSystem` · 3 · `TakeSnapshot` | 3920 | 15544 | 15424 | 15056 | 15080 | 10872 | 15432 | 3928 | 18760 |
| `IShaderSystem` · 4 · `DrawSnapshot` | 27901 | 52951 | 55659 | 56335 | 61087 | 15284 | 356152 | 13354 | 49432 |
| `IShaderSystem` · 5 · `IsUsingGraphics` | 4 | 299 | 280 | 333 | 332 | 297 | 280 | 4 | 640 |
| `IShaderSystem` · 6 · `CanUseEditorMaterials` | — | 118 | 58 | 172 | 180 | 118 | 58 | — | 176 |
| `IShaderUtil` · 9 · `BindStandardTexture` | — | 357 | 246 | 247 | 405 | — | 2648 | — | — |
| `IShaderUtil` · 31 · `GetCurrentColorCorrection` | — | 358 | 247 | 248 | 406 | — | 2649 | — | — |
| `ITexture` · 3 · `GetActualWidth` | — | 358 | 319 | 322 | 637 | — | 5140 | — | — |
| `ITexture` · 4 · `GetActualHeight` | — | 716 | 566 | 570 | 1043 | — | 7789 | — | — |
| `ITexture` · 6 · `IsTranslucent` | 574 | 5294 | 4867 | 5385 | 4475 | 1554 | 7312 | 1178 | 5646 |

### `shaderapidx12.dll`

| Interface · slot · method | menu | c1m1 | c1m2 | c1m3 | c1m4 | demo | survival | video | change |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `ICvar` · 5 · `AllocateDLLIdentifier` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 6 · `RegisterConCommand` | 23 | 23 | 23 | 23 | 23 | 23 | 23 | 23 | 23 |
| `ICvar` · 8 · `UnregisterConCommands` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 13 · `FindVar` | 5 | 7 | 7 | 7 | 7 | 7 | 7 | 5 | 9 |
| `ICvar` · 18 · `InstallGlobalChangeCallback` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 19 · `RemoveGlobalChangeCallback` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 33 · `ProcessQueuedMaterialThreadConVarSets` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IIndexBuffer` · 1 · `IndexCount` | — | 172 | 676 | 152 | 76 | 172 | 676 | — | 848 |
| `IIndexBuffer` · 2 · `IndexFormat` | 28508 | 200508 | 133471 | 233570 | 188543 | 15414 | 2782390 | 13509 | 49532 |
| `IIndexBuffer` · 3 · `IsDynamic` | 28508 | 412575 | 252806 | 531272 | 386615 | 15414 | 6785036 | 13509 | 49532 |
| `IIndexBuffer` · 7 · `Lock` | 28508 | 91044 | 80222 | 92297 | 122430 | 15420 | 1095628 | 13509 | 52377 |
| `IIndexBuffer` · 8 · `Unlock` | 28508 | 91044 | 80222 | 92297 | 122430 | 15420 | 1095628 | 13509 | 52377 |
| `IIndexBuffer` · 9 · `ModifyBegin` | — | 86 | 338 | 76 | 38 | 86 | 338 | — | 424 |
| `IMatRenderContext` · 1 · `Release` | 1 | 116042 | 82837 | 55349 | 63509 | 3 | 1608384 | 1 | 3 |
| `IMatRenderContext` · 2 · `BeginRender` | 1 | 116042 | 82837 | 55349 | 63509 | 3 | 1608384 | 1 | 3 |
| `IMatRenderContext` · 3 · `EndRender` | 1 | 116042 | 82837 | 55349 | 63509 | 3 | 1608384 | 1 | 3 |
| `IMatRenderContext` · 4 · `Flush` | 1 | 116042 | 82837 | 55349 | 63509 | 3 | 1608384 | 1 | 3 |
| `IMatRenderContext` · 147 · `GetCallQueue` | 1 | 157693 | 129307 | 106118 | 83801 | 3 | 2275357 | 1 | 3 |
| `IMaterial` · 0 · `GetName` | 28508 | 246356 | 171319 | 293179 | 265401 | 15414 | 3809888 | 13509 | 49532 |
| `IMaterial` · 1 · `GetTextureGroupName` | 15410 | 105463 | 90104 | 114136 | 139284 | 4693 | 2043119 | 6166 | 22060 |
| `IMaterial` · 7 · `InMaterialPage` | 15410 | 105463 | 90104 | 114136 | 139284 | 4693 | 2043119 | 6166 | 22060 |
| `IMaterial` · 17 · `IsTranslucent` | — | 1338 | 926 | 924 | 408 | — | 6765 | — | — |
| `IMaterial` · 18 · `IsAlphaTested` | — | — | 124 | 8 | — | — | 38 | — | — |
| `IMaterial` · 20 · `GetVertexFormat` | 28508 | 75200 | 69200 | 72965 | 97328 | 15414 | 856170 | 13509 | 49532 |
| `IMaterial` · 30 · `GetMaterialVarFlag` | — | 28132 | 17404 | 56254 | 28527 | — | 388477 | — | — |
| `IMaterial` · 54 · `RefreshPreservingMaterialVars` | — | 1490 | 1484 | 1476 | 1432 | 1287 | 1479 | — | 3600 |
| `IMaterial` · 56 · `IsPrecached` | — | 1452 | 1446 | 1438 | 1394 | 1249 | 1441 | — | 3641 |
| `IMaterialSystem` · 11 · `GetThreadMode` | 4 | 13 | 13 | 13 | 13 | 13 | 13 | 4 | 19 |
| `IMaterialSystem` · 44 · `AddReleaseFunc` | — | 1 | 1 | 1 | 1 | 1 | 1 | — | 1 |
| `IMaterialSystem` · 45 · `RemoveReleaseFunc` | — | 1 | 1 | 1 | 1 | 1 | 1 | — | 1 |
| `IMaterialSystem` · 46 · `AddRestoreFunc` | — | 1 | 1 | 1 | 1 | 1 | 1 | — | 1 |
| `IMaterialSystem` · 47 · `RemoveRestoreFunc` | — | 1 | 1 | 1 | 1 | 1 | 1 | — | 1 |
| `IMaterialSystem` · 73 · `FirstMaterial` | — | 1 | 1 | 1 | 1 | 1 | 1 | — | 2 |
| `IMaterialSystem` · 74 · `NextMaterial` | — | 1452 | 1446 | 1438 | 1394 | 1249 | 1441 | — | 3641 |
| `IMaterialSystem` · 75 · `InvalidMaterial` | — | 1453 | 1447 | 1439 | 1395 | 1250 | 1442 | — | 3643 |
| `IMaterialSystem` · 76 · `GetMaterial` | — | 1452 | 1446 | 1438 | 1394 | 1249 | 1441 | — | 3641 |
| `IMaterialSystem` · 98 · `GetRenderContext` | 1 | 116042 | 82837 | 55349 | 63509 | 3 | 1608384 | 1 | 3 |
| `IMesh` · 2 · `IVertexBuffer::GetVertexFormat` | — | 9708 | 3164 | 4955 | 6728 | — | 62240 | — | — |
| `IShaderUtil` · 5 · `GetConfig` | 57036 | 411809 | 281924 | 479381 | 456733 | 30882 | 6190564 | 27040 | 99136 |
| `IShaderUtil` · 6 · `ConvertImageFormat` | 476 | 1499 | 1308 | 1308 | 1408 | 996 | 2077 | 481 | 1165 |
| `IShaderUtil` · 7 · `GetMemRequired` | 3653 | 17735 | 16369 | 15659 | 14695 | 16278 | 16362 | 3407 | 34466 |
| `IShaderUtil` · 8 · `ImageFormatInfo` | 3653 | 17735 | 16369 | 15659 | 14695 | 16278 | 16362 | 3407 | 34466 |
| `IShaderUtil` · 9 · `BindStandardTexture` | — | 17820 | 9599 | 15439 | 18300 | 2 | 154155 | — | 4 |
| `IShaderUtil` · 14 · `InFlashlightMode` | 56409 | 331741 | 248437 | 433185 | 404224 | 30698 | 5687294 | 26863 | 98964 |
| `IShaderUtil` · 20 · `OnDrawMesh(CPrimList*)` | — | 1338 | 926 | 924 | 408 | — | 6765 | — | — |
| `IShaderUtil` · 21 · `OnDrawMesh(firstIndex, indexCount)` | 28508 | 162419 | 122894 | 210785 | 198965 | 15414 | 2951470 | 13509 | 49532 |
| `IShaderUtil` · 22 · `OnSetFlexMesh` | — | 1071 | 1803 | 2607 | 14433 | — | 175704 | — | — |
| `IShaderUtil` · 23 · `OnSetColorMesh` | — | 131464 | 91784 | 247326 | 164684 | — | 3964944 | — | — |
| `IShaderUtil` · 24 · `OnSetPrimitiveType` | 28508 | 157377 | 126684 | 216404 | 209583 | 15420 | 3094094 | 13509 | 52377 |
| `IShaderUtil` · 25 · `OnFlushBufferedPrimitives` | 15536 | 124879 | 106370 | 131714 | 185494 | 4933 | 2484036 | 6292 | 22380 |
| `IShaderUtil` · 26 · `SyncMatrices` | 28508 | 163757 | 123820 | 211709 | 199373 | 15414 | 2958235 | 13509 | 49532 |
| `IVTFTexture` · 17 · `MipCount` | 1559 | 3060 | 3074 | 2972 | 2902 | 2661 | 3076 | 1313 | 5130 |
| `IVTFTexture` · 18 · `RowSizeInBytes` | 132 | 1003 | 811 | 811 | 907 | 574 | 811 | 132 | 696 |
| `IVTFTexture` · 20 · `Format` | 12650 | 57268 | 52992 | 50760 | 47894 | 52069 | 52973 | 11666 | 109224 |
| `IVTFTexture` · 21 · `FaceCount` | 1565 | 3157 | 3114 | 3023 | 2943 | 2756 | 3116 | 1319 | 5258 |
| `IVTFTexture` · 22 · `FrameCount` | 1559 | 3060 | 3074 | 2972 | 2902 | 2661 | 3076 | 1313 | 5130 |
| `IVTFTexture` · 32 · `ComputeMipLevelDimensions` | 3653 | 17735 | 16369 | 15659 | 14695 | 16278 | 16362 | 3407 | 34466 |
| `IVTFTexture` · 33 · `ComputeMipSize` | 3653 | 17735 | 16369 | 15659 | 14695 | 16278 | 16362 | 3407 | 34466 |
| `IVTFTexture` · 37 · `ImageData` | 132 | 1003 | 811 | 811 | 907 | 574 | 811 | 132 | 696 |
| `IVTFTexture` · 38 · `ImageData` | 3614 | 17631 | 16271 | 15561 | 14594 | 16200 | 16264 | 3368 | 34359 |
| `IVertexBuffer` · 1 · `VertexCount` | — | 172 | 676 | 152 | 76 | 172 | 676 | — | 848 |
| `IVertexBuffer` · 2 · `GetVertexFormat` | 114304 | 827918 | 557895 | 883205 | 879470 | 58183 | 12834536 | 53257 | 188332 |
| `IVertexBuffer` · 3 · `IsDynamic` | 114032 | 827813 | 533344 | 1019406 | 775143 | 61668 | 9792123 | 54036 | 203818 |
| `IVertexBuffer` · 7 · `Lock` | 28508 | 84905 | 73381 | 79731 | 117677 | 15414 | 1088816 | 13509 | 49532 |
| `IVertexBuffer` · 8 · `Unlock` | 28508 | 84905 | 73381 | 79731 | 117677 | 15414 | 1088816 | 13509 | 49532 |

### `stdshader_dbg.dll`

| Interface · slot · method | menu | c1m1 | c1m2 | c1m3 | c1m4 | demo | survival | video | change |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `ICvar` · 5 · `AllocateDLLIdentifier` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 6 · `RegisterConCommand` | 6 | 6 | 6 | 6 | 6 | 6 | 6 | 6 | 6 |
| `ICvar` · 8 · `UnregisterConCommands` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 9 · `GetCommandLineValue` | 6 | 6 | 6 | 6 | 6 | 6 | 6 | 6 | 6 |
| `ICvar` · 33 · `ProcessQueuedMaterialThreadConVarSets` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystemHardwareConfig` · 32 · `GetDXSupportLevel` | 82 | 212 | 212 | 212 | 212 | 159 | 212 | 82 | 241 |
| `IMaterialSystemHardwareConfig` · 56 · `SupportsPixelShaders_2_b` | 168 | 448 | 448 | 448 | 448 | 336 | 448 | 168 | 504 |
| `IMaterialSystemHardwareConfig` · 62 · `NeedsShaderSRGBConversion` | 144 | 384 | 384 | 384 | 384 | 288 | 384 | 144 | 432 |
| `IMaterialVar` · 0 · `GetTextureValue` | 12 | 32 | 32 | 32 | 32 | 24 | 32 | 12 | 36 |
| `IMaterialVar` · 4 · `SetIntValue` | 16 | 32 | 32 | 32 | 32 | 24 | 32 | 16 | 40 |
| `IMaterialVar` · 17 · `IsDefined` | 2 | 5 | 5 | 5 | 5 | 4 | 5 | 2 | 7 |
| `IShaderInit` · 0 · `LoadTexture` | 2 | 5 | 5 | 5 | 5 | 4 | 5 | 2 | 7 |
| `IShaderSystem` · 3 · `TakeSnapshot` | 168 | 448 | 448 | 448 | 448 | 336 | 448 | 168 | 504 |
| `ITexture` · 6 · `IsTranslucent` | 12 | 32 | 32 | 32 | 32 | 24 | 32 | 12 | 36 |

### `stdshader_dx12.dll`

| Interface · slot · method | menu | c1m1 | c1m2 | c1m3 | c1m4 | demo | survival | video | change |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `IColorCorrectionSystem` · 28 · `GetCurrentColorCorrection` | — | 358 | 247 | 248 | 406 | — | 2649 | — | — |
| `ICvar` · 5 · `AllocateDLLIdentifier` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 6 · `RegisterConCommand` | 37 | 37 | 37 | 37 | 37 | 37 | 37 | 37 | 37 |
| `ICvar` · 8 · `UnregisterConCommands` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 9 · `GetCommandLineValue` | 37 | 37 | 37 | 37 | 37 | 37 | 37 | 37 | 37 |
| `ICvar` · 13 · `FindVar` | 45 | 50 | 50 | 50 | 50 | 45 | 50 | 45 | 45 |
| `ICvar` · 20 · `CallGlobalChangeCallbacks` | 3 | 3 | 3 | 3 | 3 | 3 | 3 | 3 | 3 |
| `ICvar` · 28 · `IsMaterialThreadSetAllowed` | 6 | 6 | 6 | 6 | 6 | 6 | 6 | 6 | 6 |
| `ICvar` · 31 · `QueueMaterialThreadSetValue` | 3 | 3 | 3 | 3 | 3 | 3 | 3 | 3 | 3 |
| `ICvar` · 33 · `ProcessQueuedMaterialThreadConVarSets` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `IMaterialSystemHardwareConfig` · 32 · `GetDXSupportLevel` | 18 | 51 | 51 | 51 | 51 | 45 | 51 | 18 | 75 |
| `IMaterialSystemHardwareConfig` · 54 · `GetHDRType` | 120 | 36879 | 36638 | 38210 | 36806 | 22217 | 46474 | 120 | 53659 |
| `IMaterialSystemHardwareConfig` · 61 · `GetShadowFilterMode` | — | 96 | 96 | 96 | 96 | 64 | 96 | — | 128 |
| `IMaterialSystemHardwareConfig` · 62 · `NeedsShaderSRGBConversion` | 2208 | 9208 | 9896 | 9512 | 9160 | 7048 | 9896 | 2208 | 11960 |
| `IMaterialSystemHardwareConfig` · 63 · `UsesSRGBCorrectBlending` | 607 | 191724 | 112229 | 281087 | 216772 | 130 | 3878366 | 155 | 100 |
| `IMaterialSystemHardwareConfig` · 69 · `GetHDREnabled` | — | — | 570 | 750 | 3396 | — | 44226 | — | — |
| `IMaterialVar` · 0 · `GetTextureValue` | 2056 | 74324 | 63175 | 103890 | 110371 | 2833 | 1826511 | 700 | 6176 |
| `IMaterialVar` · 3 · `SetFloatValue` | 3063 | 23754 | 23959 | 23801 | 22822 | 22416 | 24141 | 3063 | 45398 |
| `IMaterialVar` · 4 · `SetIntValue` | 4367 | 50797 | 50944 | 49273 | 47182 | 38788 | 50800 | 4367 | 84073 |
| `IMaterialVar` · 5 · `SetStringValue` | 7 | 690 | 718 | 721 | 681 | 684 | 720 | 7 | 1553 |
| `IMaterialVar` · 6 · `GetStringValue` | — | 1232 | 1027 | 1277 | 1442 | 809 | 3429 | — | 1712 |
| `IMaterialVar` · 9 · `SetVecValue(float, float, float, float)` | 4 | 305 | 286 | 339 | 338 | 303 | 286 | 4 | 652 |
| `IMaterialVar` · 10 · `SetVecValue(float, float, float)` | 39 | 5280 | 4775 | 4892 | 4932 | 4872 | 4675 | 39 | 10781 |
| `IMaterialVar` · 11 · `SetVecValue(float, float)` | 99 | 489 | 474 | 477 | 467 | 368 | 495 | 99 | 637 |
| `IMaterialVar` · 17 · `IsDefined` | 10402 | 163737 | 149566 | 197411 | 218915 | 103058 | 2435010 | 10402 | 221438 |
| `IMaterialVar` · 18 · `SetUndefined` | 4 | 462 | 501 | 434 | 442 | 460 | 501 | 4 | 1157 |
| `IMaterialVar` · 19 · `SetMatrixValue` | 101 | 503 | 487 | 489 | 479 | 378 | 508 | 101 | 655 |
| `IMaterialVar` · 20 · `GetMatrixValue` | — | 6997 | 5780 | 18394 | 2116 | — | 250313 | — | — |
| `IShaderInit` · 0 · `LoadTexture` | 241 | 5816 | 5605 | 5679 | 5523 | 4942 | 5558 | 241 | 12092 |
| `IShaderInit` · 1 · `LoadBumpMap` | 14 | 459 | 392 | 505 | 541 | 435 | 394 | 14 | 851 |
| `IShaderInit` · 2 · `LoadCubeMap` | — | 497 | 400 | 604 | 612 | 467 | 400 | — | 959 |
| `IShaderSystem` · 0 · `GetShaderAPITextureBindHandle` | — | 43684 | 32662 | 70935 | 50623 | — | 874683 | — | — |
| `IShaderSystem` · 2 · `BindTexture(one sampler)` | 1821 | 17297 | 11583 | 15205 | 53582 | 390 | 671989 | 465 | 300 |
| `IShaderSystem` · 3 · `TakeSnapshot` | 5344 | 55544 | 55400 | 55696 | 54208 | 35960 | 55344 | 5344 | 74880 |
| `IShaderSystem` · 4 · `DrawSnapshot` | 607 | 261496 | 148989 | 390942 | 265696 | 130 | 4750851 | 155 | 100 |
| `IShaderSystem` · 5 · `IsUsingGraphics` | 4 | 299 | 280 | 333 | 332 | 297 | 280 | 4 | 640 |
| `IShaderSystem` · 6 · `CanUseEditorMaterials` | — | 118 | 58 | 172 | 180 | 118 | 58 | — | 176 |
| `IShaderUtil` · 9 · `BindStandardTexture` | — | 1660 | 570 | 787 | 3396 | — | 78628 | — | — |
| `IShaderUtil` · 31 · `GetCurrentColorCorrection` | — | 358 | 247 | 248 | 406 | — | 2649 | — | — |
| `ITexture` · 3 · `GetActualWidth` | — | 2128 | 1308 | 1488 | 2030 | — | 137486 | — | — |
| `ITexture` · 4 · `GetActualHeight` | — | 3674 | 8168 | 10956 | 8036 | — | 275488 | — | — |
| `ITexture` · 6 · `IsTranslucent` | 235 | 9573 | 11806 | 8198 | 4826 | 2395 | 92707 | 235 | 5732 |
| `ITexture` · 19 · `GetImageFormat` | — | 96 | 96 | 96 | 96 | 48 | 96 | — | 144 |

### `stdshader_dx6.dll`

| Interface · slot · method | menu | c1m1 | c1m2 | c1m3 | c1m4 | demo | survival | video | change |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `ICvar` · 5 · `AllocateDLLIdentifier` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 6 · `RegisterConCommand` | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| `ICvar` · 8 · `UnregisterConCommands` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 9 · `GetCommandLineValue` | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| `ICvar` · 33 · `ProcessQueuedMaterialThreadConVarSets` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |

### `stdshader_dx7.dll`

| Interface · slot · method | menu | c1m1 | c1m2 | c1m3 | c1m4 | demo | survival | video | change |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `ICvar` · 5 · `AllocateDLLIdentifier` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 6 · `RegisterConCommand` | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| `ICvar` · 8 · `UnregisterConCommands` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 9 · `GetCommandLineValue` | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| `ICvar` · 33 · `ProcessQueuedMaterialThreadConVarSets` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |

### `stdshader_dx8.dll`

| Interface · slot · method | menu | c1m1 | c1m2 | c1m3 | c1m4 | demo | survival | video | change |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `ICvar` · 5 · `AllocateDLLIdentifier` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 6 · `RegisterConCommand` | 6 | 6 | 6 | 6 | 6 | 6 | 6 | 6 | 6 |
| `ICvar` · 8 · `UnregisterConCommands` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 9 · `GetCommandLineValue` | 6 | 6 | 6 | 6 | 6 | 6 | 6 | 6 | 6 |
| `ICvar` · 33 · `ProcessQueuedMaterialThreadConVarSets` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |

### `stdshader_dx9.dll`

| Interface · slot · method | menu | c1m1 | c1m2 | c1m3 | c1m4 | demo | survival | video | change |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `ICvar` · 5 · `AllocateDLLIdentifier` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 6 · `RegisterConCommand` | 27 | 27 | 27 | 27 | 27 | 27 | 27 | 27 | 27 |
| `ICvar` · 8 · `UnregisterConCommands` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |
| `ICvar` · 9 · `GetCommandLineValue` | 27 | 27 | 27 | 27 | 27 | 27 | 27 | 27 | 27 |
| `ICvar` · 33 · `ProcessQueuedMaterialThreadConVarSets` | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 1 |

## Instrumented slots with no observed callers

These are candidates for asserting stubs, not proof they are unused. Zero is assessed across all recorded caller modules, including SDK internals and any module not tabulated above.

- **ICallQueue:** `0 QueueFunctorInternal`.
- **IColorCorrectionSystem:** `1 Shutdown`, `5 GetLookupWeight`, `6 GetLookupWeight`, `8 LockLookup`, `10
  UnlockLookup`, `11 SetLookup`, `12 SetLookup`, `14 GetLookup`, `16 LoadLookup`, `17 CopyLookup`, `18 CopyLookup`,
  `19 ResetLookup`.
- **ICvar:** `10 FindCommandBase`, `12 FindVar`, `14 FindCommand`, `16 GetCommands`, `24 ConsolePrintf`, `25
  ConsoleDPrintf`, `26 RevertFlaggedConVars`, `29 QueueMaterialThreadSetValue`, `30 QueueMaterialThreadSetValue`,
  `34 FactoryInternalIterator`.
- **IIndexBuffer:** `0 ~IIndexBuffer`, `4 BeginCastBuffer`, `5 EndCastBuffer`, `6 GetRoomRemaining`, `11 Spew`, `12
  ValidateData`.
- **IMatRenderContext:** `13 ReadPixels`, `17 CopyRenderTargetToTexture`, `25 MultMatrix`, `26 MultMatrix`, `27
  MultMatrixLocal`, `28 MultMatrixLocal`, `33 PerspectiveX`, `34 PickMatrix`, `35 Rotate`, `36 Translate`, `42
  SetHeightClipZ`, `46 SetFogZ`, `48 FogColor3f`, `50 FogColor3ub`, `51 FogColor3ubv`, `57
  CreateStaticVertexBuffer`, `58 CreateStaticIndexBuffer`, `59 DestroyVertexBuffer`, `60 DestroyIndexBuffer`, `61
  GetDynamicVertexBuffer`, `62 GetDynamicIndexBuffer`, `63 BindVertexBuffer`, `64 BindIndexBuffer`, `65 Draw`, `66
  SelectionMode`, `67 SelectionBuffer`, `68 ClearSelectionNames`, `69 LoadSelectionName`, `70 PushSelectionName`,
  `71 PopSelectionName`, `74 OverrideDepthEnable`, `75 DrawScreenSpaceQuad`, `76 SyncToken`, `91 Unused3`, `92
  CreateMorph`, `93 DestroyMorph`, `94 BindMorph`, `95 SetFlexWeights`, `96 Unused4`, `97 Unused5`, `98 Unused6`,
  `99 Unused7`, `100 Unused8`, `110 BindLightmapTexture`, `112 CopyTextureToRenderTargetEx`, `113
  PerspectiveOffCenterX`, `125 ClearStencilBufferRectangle`, `129 GetMaxToRender`, `137 ClearBuffersObeyStencil`,
  `139 GetFogDistances`, `142 SetPIXMarker`, `151 SetGoalToneMappingScale`, `152 TurnOnToneMapping`, `156
  PerformFullScreenStencilOperation`, `161 AccumulateMorph`, `162 PushDeformation`, `163 PopDeformation`, `164
  GetNumActiveDeformations`, `165 GetMorphAccumulatorTexCoord`, `166 GetDynamicMeshEx`, `179 SetResetable`, `183
  EnableNonInteractiveMode`, `184 RefreshFrontBufferNonInteractive`, `189 IsRenderData`, `190 PrintfVA`, `191
  Printf`, `192 Knob`, `193 OverrideAlphaWriteEnable`, `194 OverrideColorWriteEnable`, `195
  ClearBuffersObeyStencilEx`, `196 AsyncCreateTextureFromRenderTarget`, `198 GetFogRadial`.
- **IMaterial:** `2 GetPreviewImageProperties`, `3 GetPreviewImage`, `15 GetLowResColorSample`, `34 SetShader`, `35
  GetNumPasses`, `36 GetTextureMemoryBytes`, `38 NeedsLightmapBlendAlpha`, `43 SetUseFixedFunctionBakedLighting`,
  `46 GetMorphFormat`, `55 WasReloadedFromWhitelist`.
- **IMaterialProxy:** `0 Init`, `1 OnBind`, `2 Release`, `3 GetMaterial`, `4 ~IMaterialProxy`.
- **IMaterialSystem:** `5 Init(shader API)`, `12 IsRenderThreadSafe`, `13 ExecuteQueued`, `19
  GetDisplayAdapterCount`, `27 SupportsMSAAMode`, `28 GetVideoCardIdentifier`, `29 SpewDriverInfo`, `30
  GetDXLevelDefaults`, `33 SupportsHDRMode`, `34 AddView`, `35 RemoveView`, `41 EvictManagedResources`, `49
  HandleDeviceLost`, `50 ShaderCount`, `51 GetShaders`, `52 ShaderFlagCount`, `53 ShaderFlagName`, `54
  GetShaderFallback`, `57 EnableEditorMaterials`, `58 SetInStubMode`, `59 DebugPrintUsedMaterials`, `60
  DebugPrintUsedTextures`, `61 ToggleSuppressMaterial`, `62 ToggleDebugMaterial`, `63 UsingFastClipping`, `64
  StencilBufferBits`, `68 ReloadTextures`, `72 IsMaterialLoaded`, `77 GetNumMaterials`, `78
  SetAsyncTextureLoadCache`, `80 IsTextureLoaded`, `84 CreateRenderTargetTexture`, `86
  CreateNamedRenderTargetTexture`, `96 ResetMaterialLightmapPageInfo`, `97 ClearBuffers`, `105 SupportsFetch4`, `106
  CreateRenderContext`, `107 SetRenderContext`, `108 SupportsCSAAMode`, `114 AllocateDynamicLightmap`, `115
  SetExcludedTextures`, `116 UpdateExcludedTextures`, `118 CompactMemory`, `119 ReloadFilesInList`, `124
  GetDisplayDeviceName`, `125 CreateTextureFromBits`, `126 OverrideRenderTargetAllocation`, `127
  NewTextureCompositor`, `128 AsyncFindTexture`, `129 CreateNamedTextureFromBitsEx`, `130
  AddTextureCompositorTemplate`, `131 VerifyTextureCompositorTemplates`.
- **IMaterialSystemHardwareConfig:** `0 HasDestAlphaBuffer`, `1 HasStencilBuffer`, `2 GetFrameBufferColorDepth`, `3
  GetSamplerCount`, `4 HasSetDeviceGammaRamp`, `7 SupportsNormalMapCompression`, `9 SupportsPixelShaders_1_4`, `12
  SupportsVertexShaders_2_0`, `16 TextureMemorySize`, `21 GetTextureStageCount`, `22 NumVertexShaderConstants`, `23
  NumPixelShaderConstants`, `25 SupportsHardwareLighting`, `26 MaxBlendMatrices`, `27 MaxBlendMatrixIndices`, `29
  MaxVertexShaderBlendMatrices`, `36 SupportsHDR`, `37 HasProjectedBumpEnv`, `38 SupportsSpheremapping`, `39
  NeedsAAClamp`, `40 NeedsATICentroidHack`, `43 PreferReducedFillrate`, `45 SpecifiesFogColorInLinearSpace`, `46
  SupportsSRGB`, `47 FakeSRGBWrite`, `51 GetVertexTextureCount`, `52 GetMaxVertexTextureDimension`, `55
  GetHardwareHDRType`, `58 StencilBufferBits`, `59 MaxViewports`, `60 OverrideStreamOffsetSupport`, `64
  SupportsShaderModel_3_0`, `66 MaxHWMorphBatchCount`, `68 SupportsHDRMode`, `72 SupportsFetch4`.
- **IMaterialSystemStub:** `0 Connect`, `1 Disconnect`, `2 QueryInterface`, `3 Init()`, `4 Shutdown`, `5 Init(shader
  API)`, `6 SetShaderAPI`, `7 SetAdapter`, `8 ModInit`, `9 ModShutdown`, `10 SetThreadMode`, `11 GetThreadMode`, `12
  IsRenderThreadSafe`, `13 ExecuteQueued`, `14 GetHardwareConfig`, `15 UpdateConfig`, `16 OverrideConfig`, `17
  GetCurrentConfigForVideoCard`, `18 GetRecommendedConfigurationInfo`, `19 GetDisplayAdapterCount`, `20
  GetCurrentAdapter`, `21 GetDisplayAdapterInfo`, `22 GetModeCount`, `23 GetModeInfo`, `24 AddModeChangeCallBack`,
  `25 GetDisplayMode`, `26 SetMode`, `27 SupportsMSAAMode`, `28 GetVideoCardIdentifier`, `29 SpewDriverInfo`, `30
  GetDXLevelDefaults`, `31 GetBackBufferDimensions`, `32 GetBackBufferFormat`, `33 SupportsHDRMode`, `34 AddView`,
  `35 RemoveView`, `36 SetView`, `37 BeginFrame`, `38 EndFrame`, `39 Flush`, `40 SwapBuffers`, `41
  EvictManagedResources`, `42 ReleaseResources`, `43 ReacquireResources`, `44 AddReleaseFunc`, `45
  RemoveReleaseFunc`, `46 AddRestoreFunc`, `47 RemoveRestoreFunc`, `48 ResetTempHWMemory`, `49 HandleDeviceLost`,
  `50 ShaderCount`, `51 GetShaders`, `52 ShaderFlagCount`, `53 ShaderFlagName`, `54 GetShaderFallback`, `55
  GetMaterialProxyFactory`, `56 SetMaterialProxyFactory`, `57 EnableEditorMaterials`, `58 SetInStubMode`, `59
  DebugPrintUsedMaterials`, `60 DebugPrintUsedTextures`, `61 ToggleSuppressMaterial`, `62 ToggleDebugMaterial`, `63
  UsingFastClipping`, `64 StencilBufferBits`, `65 UncacheAllMaterials`, `66 UncacheUnusedMaterials`, `67
  CacheUsedMaterials`, `68 ReloadTextures`, `69 ReloadMaterials`, `70 CreateMaterial`, `71 FindMaterial`, `72
  IsMaterialLoaded`, `73 FirstMaterial`, `74 NextMaterial`, `75 InvalidMaterial`, `76 GetMaterial`, `77
  GetNumMaterials`, `78 SetAsyncTextureLoadCache`, `79 FindTexture`, `80 IsTextureLoaded`, `81
  CreateProceduralTexture`, `82 BeginRenderTargetAllocation`, `83 EndRenderTargetAllocation`, `84
  CreateRenderTargetTexture`, `85 CreateNamedRenderTargetTextureEx`, `86 CreateNamedRenderTargetTexture`, `87
  CreateNamedRenderTargetTextureEx2`, `88 BeginLightmapAllocation`, `89 EndLightmapAllocation`, `90
  AllocateLightmap`, `91 AllocateWhiteLightmap`, `92 UpdateLightmap`, `93 GetNumSortIDs`, `94 GetSortInfo`, `95
  GetLightmapPageSize`, `96 ResetMaterialLightmapPageInfo`, `97 ClearBuffers`, `98 GetRenderContext`, `99
  SupportsShadowDepthTextures`, `100 BeginUpdateLightmaps`, `101 EndUpdateLightmaps`, `102 Lock`, `103 Unlock`, `104
  GetShadowDepthTextureFormat`, `105 SupportsFetch4`, `106 CreateRenderContext`, `107 SetRenderContext`, `108
  SupportsCSAAMode`, `109 RemoveModeChangeCallBack`, `110 FindProceduralMaterial`, `111 GetNullTextureFormat`, `112
  AddTextureAlias`, `113 RemoveTextureAlias`, `114 AllocateDynamicLightmap`, `115 SetExcludedTextures`, `116
  UpdateExcludedTextures`, `117 IsInFrame`, `118 CompactMemory`, `119 ReloadFilesInList`, `120 AllowThreading`, `121
  FindMaterialEx`, `122 SetRenderTargetFrameBufferSizeOverrides`, `123 GetRenderTargetFrameBufferDimensions`, `124
  GetDisplayDeviceName`, `125 CreateTextureFromBits`, `126 OverrideRenderTargetAllocation`, `127
  NewTextureCompositor`, `128 AsyncFindTexture`, `129 CreateNamedTextureFromBitsEx`, `130
  AddTextureCompositorTemplate`, `131 VerifyTextureCompositorTemplates`, `132 GetRenderBackend`, `133
  SuspendTextureStreaming`, `134 ResumeTextureStreaming`, `135 SetRealMaterialSystem`.
- **IMaterialVar:** `8 GetFourCCValue`, `15 GetMaterialValue`, `21 MatrixIsIdentity`, `22 CopyFrom`, `23
  SetValueAutodetectType`, `25 SetVecComponentValue`, `29 GetVecValueInternal`, `30 VectorSizeInternal`.
- **IMesh:** `1 IVertexBuffer::VertexCount`, `3 IVertexBuffer::IsDynamic`, `4 IVertexBuffer::BeginCastBuffer`, `5
  IVertexBuffer::EndCastBuffer`, `6 IVertexBuffer::GetRoomRemaining`, `7 IVertexBuffer::Lock`, `8
  IVertexBuffer::Unlock`, `9 IVertexBuffer::Spew`, `10 IVertexBuffer::ValidateData`, `15 CopyToMeshBuilder`, `16
  Spew`, `17 ValidateData`, `19 ModifyBegin`, `25 MarkAsDrawn`, `26 ComputeMemoryUsed`.
- **IMorph:** `0 Lock`, `1 AddMorph`, `2 Unlock`.
- **IShaderDLLInternal:** `3 GetShader`, `4 Connect(factory)`, `5 Disconnect()`.
- **IShaderSystem:** `1 BindTexture(two samplers)`.
- **IShaderUtil:** `0 Connect`, `1 Disconnect`, `2 QueryInterface`, `3 Init`, `4 Shutdown`, `10
  GetLightmapDimensions`, `15 NoteAnisotropicLevel`, `16 InEditorMode`, `17 GetBoundMorphFormat`, `18
  GetRenderTargetEx`, `19 DrawClearBufferQuad`, `27 SyncMatrix`, `28 BindStandardVertexTexture`, `29
  GetStandardTextureDimensions`, `30 MaxHWMorphBatchCount`, `32 OnThreadEvent`, `33 GetThreadMode`, `34
  IsRenderThreadSafe`, `35 UncacheUnusedMaterials`.
- **IStudioRender:** `7 Mat_Stub`, `9 GetCurrentConfig`, `12 RefreshStudioHdr`, `17
  SetAmbientLightColors(Vector4D)`, `24 GetNumLODs`, `25 GetLODSwitchValue`, `26 SetLODSwitchValue`, `38
  ComputeLightingConstDirectional`, `41 ComputeModelLod`, `42 GetPerfStats`, `43 GetTriangles`, `46 DrawModelArray`,
  `47 GetMaterialOverride`.
- **ITexture:** `8 GetLowResColorSample`, `14 GetApproximateVidMemBytes`, `16 IsVolumeTexture`, `17
  GetMappingDepth`, `18 GetActualDepth`, `20 GetNormalDecodeMode`, `23 IsNormalMap`, `26 SwapContents`, `28
  ForceLODOverride`, `29 SaveToFile`, `30 CopyToStagingTexture`.
- **ITextureCompositor:** `0 AddRef`, `1 Release`, `2 GetRefCount`, `3 Update`, `4 GetResultTexture`, `5
  GetResolveStatus`, `6 ScheduleResolve`, `7 ~ITextureCompositor`.
- **IVTFTexture:** `2 SetBumpScale`, `3 SetReflectivity`, `5 SetResourceData`, `7 HasResourceEntry`, `10 Serialize`,
  `11 LowResFileInfo`, `12 ImageFileInfo`, `24 BumpScale`, `30 IsNormalMap`, `31 IsVolumeTexture`, `42
  GenerateSpheremap`, `43 GenerateHemisphereMap`, `44 FixCubemapFaceOrientation`, `45 GenerateMipmaps`, `46
  PutOneOverMipLevelInAlpha`, `47 ComputeReflectivity`, `48 ComputeAlphaFlags`, `49 ConstructLowResImage`, `50
  PostProcess`, `51 MatchCubeMapBorders`, `52 SetAlphaTestThreshholds`, `53 SetPostProcessingSettings`, `55
  GetMipmapRange`.
- **IVertexBuffer:** `0 ~IVertexBuffer`, `4 BeginCastBuffer`, `5 EndCastBuffer`, `6 GetRoomRemaining`, `9 Spew`, `10
  ValidateData`.

## Slots not instrumented

No matching loaded implementation was available in the scanned images; these are not candidates inferred from zero.

- **IShader:** `0 GetName`, `1 GetFallbackShader`, `2 GetNumParams`, `3 InitShaderParams`, `4 InitShaderInstance`, `5 DrawElements`, `6 GetParamName`, `7 GetParamHelp`, `8 GetParamType`, `9 GetParamDefault`, `10 ComputeModulationFlags`, `11 NeedsPowerOfTwoFrameBufferTexture`, `12 NeedsFullFrameBufferTexture`, `13 IsTranslucent`, `14 GetParamFlags`, `15 GetFlags`.

The `GetShaders` and `ShaderDLL004::GetShader` handoff slots registered zero calls in this matrix.

## Stage 4 ownership

Ranges are inclusive and use the stage-0 MSVC slot numbers, including the secondary `IIndexBuffer`
vptr. The first non-dash scenario above is each measured slot's first gate. The last column identifies
additional exercises for SDK inlines, linked L4D2 source callers, and direct backend calls.

| Surface and slots | Package/provider | Additional exercise or contract |
|---|---|---|
| `IMaterialSystem` 0–49, 55–58, 63–64 | 1 System | Both `Init` paths, config/resize, frame boundary and recovery. |
| `IMaterialSystem` 97–99, 102–109, 111, 117–118, 120, 124, 132 | 1 System | TLS selection, nested Lock, caps. |
| `IMaterialSystem` 59, 61–62, 65–67, 69–77, 110, 119, 121 | 2 Materials | Client proxies, sv_pure, reload. |
| `IMaterialSystem` 50–54 | 3 Shaders | Shader enumeration and fallback. |
| `IMaterialSystem` 60, 68, 78–87, 112–113, 115–116 | 4 Textures | Mode-dependent RT sizes, aliases, exclusion. |
| `IMaterialSystem` 122–123, 125–131, 133–134 | 4 Textures | RT overrides, raw upload, streaming and async. |
| `IMaterialSystem` 88–96, 100–101, 114 | 5 Lightmaps | c1m1 map load, changelevel, page order and style updates. |
| `IMaterialSystemHardwareConfig` 0–73 | 1 forwards device object | Calls go to the backend; no local cap table. |
| `IShaderUtil` 0–35 | 1 Shader util | 4/5/6 supply immediate state; 7 intercepts producer static mesh calls. |
| `IShaderSystem` 0–6; `IShaderInit` 0–2 | 3 Shaders | Shaderlib texture/frame binding and opaque passes. |
| `IShaderDLLInternal` 0–3; `IShader` 0–15 | 3 consumes DLLs | Startup DLL discovery, fallback, warmup and draw. |
| `IMaterial` 0–56; `IMaterialVar` 0–30 | 2 Materials | Add-on VMT/subrect, server refs, shaderlib fast field access. |
| `IMaterialProxy` 0–4 | 2 consumes game proxies | Factory-owned proxies run on the producer, before bind. |
| `ITexture` 0–32; `IVTFTexture` 0–55 | 4 Textures | Menu/video regenerators, `BDownload`, new VTF formats. |
| `IColorCorrectionSystem` 0–28 | 4 Color correction | c1m1 post; LUT load, weight and restore. |
| `IMatRenderContext` 0–53, 66–142, 148–165, 167–184 | 6 Context | Immediate state; includes 4's LUTs and 5's pages. |
| `IMatRenderContext` 54–65, 143–146, 166 | 6 Geometry | `CMeshBuilder`, studio streams/overrides, displacement batches. |
| `IMatRenderContext` 190–198 | 6 Context | Includes radial fog; 4 supplies texture for async readback. |
| `IMesh` 0–26; `IVertexBuffer` 0–10; `IIndexBuffer` 0–12 | 6 Geometry, 7 Queue | Real device meshes on immediate. |
| `IMatRenderContext` 147, 185–189; `ICallQueue` 0 | 7 Queue | Inline functors and `CMatRenderData`; prefix drain and pinning. |
| All stateful context commands | 7 Queue, over 6 | Producer mirror updates before append; ordered replay. |
| `IMorph` 0–2; `ITextureCompositor` 0–7 | 6 and 4 respectively | Optional; no measured L4D2 use. |
| `IMaterialSystemStub` 0–135, `VMaterialSystem080` | SDK only | Compatibility interface not exposed by owned 082. |
| `IShaderDLLInternal` 4–5 | SDK only | SDK material factory tail; not used for shader DLL discovery. |
| `ICvar` 0–34 | 1 forwards vstdlib | Shared app-system singleton, not reimplemented. |
| `IStudioRender` 0–47 | Stage 3 | All studio slots out of stage 4; public material calls in this table. |

Additional joins not represented as owned vtable slots:

- **1:** `VMaterialSystemConfig002` is the definitive config data, not an interface object. The launcher keeps
  dedicated servers and DX9 stock. Other backend versions, e.g. the dynamic API, resolve through the device factory.
- **2:** `replace_proxy_IMaterialProxy003` is consumed from the game when available. SDK material-var inline reads
  bypass vtables; cache data and bank selection must agree. No direct `IMaterialVar::Create` or `Destroy` source caller.
- **3:** `MaterialSystemDX12Host001::DrawMaterial` replaces the backend's private material slot 71 only on the
  owned path. Native shader stages and shader-side fog combos stay in the backend API.
- **5:** The same host interface lends ordered pages and the two white handles inside a material transaction;
  engine bridge publishes the final face-to-page generation, not the allocation call alone.
- **6/7:** Shader API layout and `VertexFormatSize` are backend-owned; replay never reconstructs a queue mesh from
  a private stock pointer. `GetFogRadial` is a real state query even without a counted caller.
- No user of the optional morph/compositor interfaces was recorded. Source calls in other game targets do not
  require the owned L4D2 host to provide those features. Draw quads, pixel reads, separate dynamic buffers, and
  the queued inlines still need usable implementations when reached by L4D2.
