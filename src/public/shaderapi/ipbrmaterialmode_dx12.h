// Material snapshot mode, independent of lighting maps and view recording.
#pragma once

#include "tier1/interface.h"

#define PBR_MATERIAL_MODE_DX12_INTERFACE_VERSION "PbrMaterialModeDX12_001"

class IPbrMaterialModeDX12
{
public:
	virtual void Request( bool enabled ) = 0;
	virtual bool Pending() const = 0;
	// Commit only while refreshing snapshots inside the material host transaction.
	virtual bool Commit() = 0;
	virtual bool Enabled() const = 0;
};

inline IPbrMaterialModeDX12 *QueryPbrMaterialModeDX12()
{
	CreateInterfaceFn factory = Sys_GetFactory( "shaderapidx12" );
	return factory ? static_cast<IPbrMaterialModeDX12 *>( factory( PBR_MATERIAL_MODE_DX12_INTERFACE_VERSION, nullptr ) ) : nullptr;
}
