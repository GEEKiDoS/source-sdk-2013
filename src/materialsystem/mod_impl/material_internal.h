// Private material loading, proxy and parameter-bank contracts.
#pragma once

#include "filesystem.h"
#include "materialsystem/imaterialvar.h"
#include "tier1/utlvector.h"

class IMaterialProxy;
class IMaterialProxyFactory;
class KeyValues;
class IStudioDepthMaterialVarsDX12;

namespace materialsystem_mod
{
class CMaterialVar;

namespace packet
{
struct MaterialVarDelta;
}

inline constexpr int kMaterialNameLength = 256;
using VmtFiles = CUtlVector<FileNameHandle_t>;

struct VmtCaps
{
	int dxLevel, gpuLevel;
	bool pixelShaders2b, hdr, srgb, lowFill;
};

bool NormalizeMaterialName( const char *name, char ( &out )[kMaterialNameLength] );
const char *FormatMaterialAssetPath( const char *name, const char *extension, char *out, int capacity );
KeyValues *LoadVmt( IFileSystem &fs, const char *name, VmtFiles &files, KeyValues *definition = nullptr );
KeyValues *FindVmtBlock( KeyValues &root, const char *name );
KeyValues *VmtFallbackBlock( KeyValues &root, const char *shader, const VmtCaps &caps );
const char *VmtParameterName( const char *key, const VmtCaps &caps );
uint32 VmtMaterialFlag( const char *key );
void WarnMaterialOnce( const char *name, const char *reason, const char *detail = "" );

class CMaterialProxies
{
public:
	~CMaterialProxies();
	void Load( IMaterial &material, KeyValues *keys );
	void Clear();
	void Bind( void *proxyData );
	IMaterial *Replacement( IMaterial &material ) const;

	bool IsEmpty() const { return m_Proxies.IsEmpty(); }

private:
	IMaterialProxy *m_Replacement = nullptr;
	CUtlVector<IMaterialProxy *> m_Proxies;
};

class CMaterialVarBank
{
public:
	static void Pair( CMaterialVar &producer, CMaterialVar &replay, int index, uint32 &changeID );
	static void Unpair( CMaterialVar &var );
	static void Apply( CMaterialVar &var, const packet::MaterialVarDelta &delta );
	static packet::MaterialVarDelta Capture( const CMaterialVar &var );
	static CMaterialVar &Current( CMaterialVar &var );
	static const CMaterialVar &Current( const CMaterialVar &var );
	static void Set( CMaterialVar &var, const packet::MaterialVarDelta &delta );
	static bool InReplay();
};

// A typed VMT value can still be undefined (e.g. an empty texture declaration).
void SetVmtVar( IMaterialVar &var, const char *value, int declaredType = -1 );
void ClearMaterialVarSymbols();
void EnsureMaterialTextures( IMaterial *material );
IStudioDepthMaterialVarsDX12 &StudioDepthMaterialVars();
IMaterialVar **ReplayLocalMaterialParams( IMaterial &material );
} // namespace materialsystem_mod
