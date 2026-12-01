// Own volume settings and reduced-resolution history; the backend records the three graphics draws.
#include "scene_effects_dx12.h"
#include <cstring>

namespace materialsystem_mod
{
void CSceneVolumetrics::Begin( const DX12VolumetricSettings &settings )
{
	// Changes in the participating medium invalidate its previous scattering.
	if ( memcmp( m_Settings.medium, settings.medium, sizeof( settings.medium ) ) ||
		memcmp( m_Settings.sunMedium, settings.sunMedium, sizeof( settings.sunMedium ) ) ||
		memcmp( m_Settings.beamMedium, settings.beamMedium, sizeof( settings.beamMedium ) ) ||
		m_Settings.control[1] != settings.control[1] )
		m_HistoryFrame = ~0ull;
	m_Settings = settings;
	const auto *previous = m_HistoryFrame != ~0ull ? &m_HistoryCamera : nullptr;
	TextureBackend().BeginVolumeScope( settings, previous, m_HistoryFrame );
}

void CSceneVolumetrics::Draw()
{
	auto &backend = TextureBackend();
	shaderapidx12::VolumetricSceneViewDX12 view;
	if ( backend.SnapshotVolume( view ) )
	{
		const auto &camera = view.camera;
		const int footprint = m_Settings.control[0] <= 8 ? 4 : 2;
		const int width = ( static_cast<int>( camera.viewport[2] ) + footprint - 1 ) / footprint;
		const int height = ( static_cast<int>( camera.viewport[3] ) + footprint - 1 ) / footprint;
		const auto previous = m_History[m_HistoryIndex].Handle();
		constexpr auto color = IMAGE_FORMAT_RGBA16161616F;
		if ( m_Scatter.Resize( width, height, color, 0, "DX12_VolumetricScatter" ) &&
			m_Depth.Resize( width, height, IMAGE_FORMAT_R32F, 0, "DX12_VolumetricDepth" ) &&
			m_History[0].Resize( width, height, color, 0, "DX12_VolumetricHistory0" ) &&
			m_History[1].Resize( width, height, color, 0, "DX12_VolumetricHistory1" ) )
		{
			const int next = m_HistoryIndex ^ 1;
			const auto current = m_History[m_HistoryIndex].Handle();
			const bool history = view.historyValid && previous == current;
			const shaderapidx12::VolumetricTargetsDX12 targets{
				m_Scatter.Handle(), m_Depth.Handle(), current, m_History[next].Handle()
			};
			if ( backend.RecordVolume( targets, m_HistoryCamera, history ) )
			{
				m_HistoryIndex = next;
				m_HistoryFrame = view.frame;
				m_HistoryCamera = camera;
			}
		}
	}
	backend.EndVolumeScope();
}

void CSceneVolumetrics::Release()
{
	m_Scatter.Release();
	m_Depth.Release();
	for ( auto &history : m_History )
		history.Release();
	m_HistoryFrame = ~0ull;
	m_HistoryIndex = 0;
}
} // namespace materialsystem_mod
