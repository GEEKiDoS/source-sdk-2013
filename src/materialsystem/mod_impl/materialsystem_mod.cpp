// Publish the owned material-system app system and DX12 host.
#include "mod_core.h"

extern "C" __declspec( dllexport ) void *CreateInterface( const char *pName, int *pResult )
{
	return materialsystem_mod::CreateOwnedInterface( pName, pResult );
}
