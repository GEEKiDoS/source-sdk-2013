#pragma once
#include "shaderlib/cshader.h"
class l4i2_smaa_cs51_Static_Index
{
	unsigned int m_nPASS : 2;
#ifdef _DEBUG
	bool m_bPASS : 1;
#endif	// _DEBUG
public:
	void SetPASS( int i )
	{
		Assert( i >= 0 && i <= 2 );
		m_nPASS = i;
#ifdef _DEBUG
		m_bPASS = true;
#endif	// _DEBUG
	}

	l4i2_smaa_cs51_Static_Index(  )
	{
		m_nPASS = 0;
#ifdef _DEBUG
		m_bPASS = false;
#endif	// _DEBUG
	}

	int GetIndex() const
	{
		Assert( m_bPASS );
		return ( 1 * m_nPASS ) + 0;
	}
};

#define shaderStaticTest_l4i2_smaa_cs51 csh_forgot_to_set_static_PASS


class l4i2_smaa_cs51_Dynamic_Index
{
public:
	l4i2_smaa_cs51_Dynamic_Index(  )
	{
	}

	int GetIndex() const
	{
		return 0;
	}
};

#define shaderDynamicTest_l4i2_smaa_cs51 1

