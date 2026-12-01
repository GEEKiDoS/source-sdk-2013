// Resolve and run game material proxies on the producer.
#include "material_internal.h"

#include "materialsystem/imaterialproxy.h"
#include "materialsystem/imaterialproxyfactory.h"
#include "mod_core.h"
#include "tier1/KeyValues.h"
#include "tier1/strtools.h"

namespace materialsystem_mod
{
CMaterialProxies::~CMaterialProxies()
{
	Clear();
}

void CMaterialProxies::Load( IMaterial &material, KeyValues *keys )
{
	Assert( ThreadInMainThread() );
	Clear();
	auto *factory = MaterialSystem().GetMaterialProxyFactory();
	if ( !keys || !factory )
		return;

	for ( KeyValues *key = keys->GetFirstTrueSubKey(); key; key = key->GetNextTrueSubKey() )
	{
		const char *name = key->GetName();
		if ( !*name || *name == '%' )
			continue;
		IMaterialProxy *proxy = factory->CreateProxy( name );
		if ( !proxy )
		{
			WarnMaterialOnce( material.GetName(), "unknown proxy", name );
			continue;
		}
		if ( !proxy->Init( &material, key ) )
		{
			factory->DeleteProxy( proxy );
			WarnMaterialOnce( material.GetName(), "proxy failed to initialize", name );
			continue;
		}
		m_Proxies.AddToTail( proxy );
		if ( !m_Replacement && !V_stricmp( name, "replace_proxy" ) )
			m_Replacement = proxy;
	}
}

void CMaterialProxies::Clear()
{
	if ( auto *factory = MaterialSystem().GetMaterialProxyFactory() )
	{
		for ( int i = m_Proxies.Count(); i-- > 0; )
			factory->DeleteProxy( m_Proxies[i] );
	}
	m_Proxies.RemoveAll();
	m_Replacement = nullptr;
}

void CMaterialProxies::Bind( void *proxyData )
{
	Assert( ThreadInMainThread() );
	for ( IMaterialProxy *proxy : m_Proxies )
		proxy->OnBind( proxyData );
}

IMaterial *CMaterialProxies::Replacement( IMaterial &material ) const
{
	IMaterial *replacement = m_Replacement ? m_Replacement->GetMaterial() : nullptr;
	return replacement ? replacement : &material;
}
} // namespace materialsystem_mod
