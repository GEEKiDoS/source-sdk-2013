#pragma once

#include "shaderapi/projected_light_limits.h"
#include "tier1/strtools.h"
#include "tier1/utlstringtoken.h"

struct ProjectedLightSceneNamesDX12
{
	CUtlStringToken table{ "ProjectedLightTable" };
	CUtlStringToken cookies[DX12_PBR_MAX_PROJECTED_LIGHTS];
	CUtlStringToken depths[DX12_PBR_MAX_PROJECTED_LIGHTS];

	ProjectedLightSceneNamesDX12()
	{
		char name[32];
		for ( int i = 0; i < DX12_PBR_MAX_PROJECTED_LIGHTS; ++i )
		{
			V_snprintf( name, sizeof( name ), "ProjectedLightCookie%d", i );
			cookies[i] = MakeStringToken( name );
			V_snprintf( name, sizeof( name ), "ProjectedLightDepth%d", i );
			depths[i] = MakeStringToken( name );
		}
	}
};

inline const ProjectedLightSceneNamesDX12 &ProjectedLightSceneNames()
{
	static const ProjectedLightSceneNamesDX12 names;
	return names;
}
