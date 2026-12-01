//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Motion vector pass state shared by the DX12 shader API
//
//=============================================================================//

#ifndef MOTION_VECTORS_DX12_H
#define MOTION_VECTORS_DX12_H
#pragma once

#include "materialsystem/shaderapidx12/native_engine_cbuffers_dx12.h"
#include "tier1/utlhashtable.h"
#include "tier1/utlvector.h"
#include <cstdint>

namespace shaderapidx12
{

enum class MotionPassStateDX12 : uint8_t
{
	None,
	Active,
	Suppressed
};

struct MotionHistoryEntryDX12
{
	uint32_t offset = 0;
	uint32_t count = 0;
	uint64_t materialVS = 0;
};

struct MotionHistoryTableDX12 : CUtlHashtable<uint64_t, MotionHistoryEntryDX12>
{
	CUtlVector<float> rows;

	void Clear()
	{
		RemoveAll();
		rows.RemoveAll();
	}

	void PrepareWriter( const MotionHistoryTableDX12 &previous )
	{
		Clear();
		// RemoveAll preserves storage, but the hashtable's first insertion shrinks a sparsely occupied table.
		// Use the measured high water of both frame slots as its minimum, and grow the other slot before draws.
		m_nMinSize = MAX( m_nMinSize, MAX( m_table.Count(), previous.m_table.Count() ) );
		if ( m_table.Count() < m_nMinSize )
			DoRealloc( m_nMinSize );
		rows.EnsureCapacity( previous.rows.Count() );
	}
};

struct ShaderRecordDX12;
// Reflects a native record's cbuffers once (shaderapi_dx12.cpp); shared with the private motion shaders.
bool ReflectNativeCBuffersDX12( ShaderRecordDX12 *pRecord );

} // namespace shaderapidx12

#endif // MOTION_VECTORS_DX12_H
