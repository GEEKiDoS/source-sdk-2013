#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <windows.h>
#include "shaderapi/ishaderapidx12lighting.h"
#include "tier1/utlvector.h"

// A cell is not a visibility answer: a wall can split even the smallest cell. Instead
// bound the entire pencil of segments joining this receiver box to the emitter. Mixed
// cells (including grazing faces) always use the normal, individually clipped ray.
namespace shaderapidx12
{
enum class ModelCellResult : char
{
	Mixed,
	Clear,
	Blocked
};

struct ModelRayInterval
{
	double lo, hi;

	void Clip( double a, double b ) // parameter range in which a + t * (b-a) >= 0
	{
		if ( a < 0.0 )
		{
			if ( b < 0.0 )
				hi = -1.0;
			else
				lo = std::max( lo, a / ( a - b ) );
		}
		else if ( b < 0.0 )
			hi = std::min( hi, a / ( a - b ) );
	}
};

inline ModelCellResult ClassifyModelLightCell( const CUtlVector<DX12ModelLightNode> &nodes, const Vector &center, const Vector &light )
{
	struct Part
	{
		int node;
		ModelRayInterval possible, certain;
	};

	Part stack[64] = { { 0, { 0, 1 }, { 0, 1 } } };
	int count = 1;
	bool mixed = false;
	while ( count )
	{
		const Part part = stack[--count];
		if ( part.node < 0 )
		{
			if ( part.node == -2 )
			{
				// At this t every ray is strictly inside the same solid leaf.
				if ( part.certain.lo < part.certain.hi )
					return ModelCellResult::Blocked;
				mixed = true;
			}
			continue;
		}
		const auto &n = nodes[part.node];
		const auto distance = [&]( const Vector &p )
		{
			return double( n.plane[0] ) * p.x + double( n.plane[1] ) * p.y + double( n.plane[2] ) * p.z - n.plane[3];
		};
		const double a = distance( center ), b = distance( light );
		// Support of an axis-aligned box on this plane. Both endpoints include headroom
		// for the 1/32-unit bias and floating-point BSP clipping at Source world scale.
		const double norm = fabs( n.plane[0] ) + fabs( n.plane[1] ) + fabs( n.plane[2] );
		const double r0 = 16.5 * norm, r1 = 0.5 * norm;
		for ( int side = 0; side < 2; ++side )
		{
			if ( n.children[side] == -1 )
				continue;
			Part child = { n.children[side], part.possible, part.certain };
			const double sa = side ? -a : a, sb = side ? -b : b;
			child.possible.Clip( sa + r0, sb + r1 );
			if ( child.possible.lo > child.possible.hi )
				continue;
			child.certain.Clip( sa - r0, sb - r1 );
			if ( count == ARRAYSIZE( stack ) )
				return ModelCellResult::Mixed;
			stack[count++] = child;
		}
	}
	return mixed ? ModelCellResult::Mixed : ModelCellResult::Clear;
}

// Recording-owner cache; workers write only the entry assigned to them. Neither
// draw nor submit waits for a cell. On a cold/busy/mixed cell use the ordinary ray.
class ModelLightCellsDX12
{
public:
	struct Cell
	{
		std::atomic<bool> ready{ true };
		bool valid = false;
		Vector center;
		int count = 0;
		std::array<ModelCellResult, 256> result;
	};

	~ModelLightCellsDX12()
	{
		for ( auto &lane : m_Lanes )
			if ( lane.work )
			{
				WaitForThreadpoolWorkCallbacks( lane.work, FALSE );
				CloseThreadpoolWork( lane.work );
			}
	}

	// Map admission only. The map keeps both input spans alive until these workers have retired.
	void Initialize( const CUtlVector<DX12ModelLightNode> &nodes, const CUtlVector<DX12LightingSelectedLight> &lights )
	{
		if ( nodes.IsEmpty() || lights.IsEmpty() )
			return;
		m_Count = MIN( lights.Count(), 256 );
		for ( auto &lane : m_Lanes )
		{
			lane.nodes = &nodes;
			lane.lights = &lights;
			lane.work = CreateThreadpoolWork( Build, &lane, nullptr );
		}
	}

	const Cell *Lookup( const Vector &origin ) const
	{
		Vector center;
		const int index = Locate( origin, center );
		if ( index < 0 )
			return nullptr;
		const Cell &cell = m_Cells[index];
		return cell.ready.load( std::memory_order_acquire ) && cell.valid && cell.center == center ? &cell : nullptr;
	}

	// Called at the next view boundary, never from model constant preparation.
	void Prefetch( const Vector *origins, int count )
	{
		for ( auto &lane : m_Lanes )
		{
			if ( !lane.work || lane.busy.load( std::memory_order_acquire ) )
				continue;
			while ( count )
			{
				--count;
				Vector center;
				const int index = Locate( *origins++, center );
				if ( index < 0 )
					continue;
				Cell &cell = m_Cells[index];
				if ( !cell.ready.load( std::memory_order_acquire ) || ( cell.valid && cell.center == center ) )
					continue;
				cell.center = center;
				cell.valid = true;
				cell.count = m_Count;
				cell.ready.store( false, std::memory_order_relaxed );
				lane.cell = &cell;
				lane.busy.store( true, std::memory_order_relaxed );
				SubmitThreadpoolWork( lane.work );
				break;
			}
		}
	}

private:
	int Locate( const Vector &origin, Vector &center ) const
	{
		if ( !m_Count || !( fabsf( origin.x ) < 32768 && fabsf( origin.y ) < 32768 && fabsf( origin.z ) < 32768 ) )
			return -1;
		const int x = int( floorf( origin.x / 32 ) ), y = int( floorf( origin.y / 32 ) );
		const int z = int( floorf( origin.z / 32 ) );
		center.Init( x * 32 + 16, y * 32 + 16, z * 32 + 16 );
		const uint32 hash = uint32( x ) * 73856093u ^ uint32( y ) * 19349663u ^ uint32( z ) * 83492791u;
		return int( hash % m_Cells.size() );
	}

	struct Lane
	{
		std::atomic<bool> busy{ false };
		PTP_WORK work = nullptr;
		Cell *cell = nullptr;
		const CUtlVector<DX12ModelLightNode> *nodes = nullptr;
		const CUtlVector<DX12LightingSelectedLight> *lights = nullptr;
	};

	static void CALLBACK Build( PTP_CALLBACK_INSTANCE, void *context, PTP_WORK )
	{
		Lane &lane = *static_cast<Lane *>( context );
		Cell &cell = *lane.cell;
		for ( int i = 0; i < cell.count; ++i )
		{
			const auto &p = ( *lane.lights )[i].origin;
			cell.result[i] = ClassifyModelLightCell( *lane.nodes, cell.center, Vector( p[0], p[1], p[2] ) );
		}
		cell.ready.store( true, std::memory_order_release );
		lane.busy.store( false, std::memory_order_release );
	}

	std::array<Cell, 1024> m_Cells;
	Lane m_Lanes[2];
	int m_Count = 0;
};
} // namespace shaderapidx12
