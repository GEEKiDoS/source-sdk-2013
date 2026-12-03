// Resolve material and published scene views into native pixel bindings at the ordered draw position.
#include "shaderapi_dx12.h"
#include "../mod_impl/mod_dx12_host.h"

namespace shaderapidx12
{
namespace
{
constexpr uint32 kSpace5 = 1, kSpace6 = 2;

bool HasExplicitView( const TextureViewDX12 &view )
{
	return view.firstMip || view.mipCount || view.format != DXGI_FORMAT_UNKNOWN || view.plane || view.srgb || view.frame;
}

bool SameView( const TextureViewDX12 &a, const TextureViewDX12 &b )
{
	return a.firstMip == b.firstMip && a.mipCount == b.mipCount && a.format == b.format && a.plane == b.plane &&
	    a.srgb == b.srgb && a.frame == b.frame;
}

D3D12_CPU_DESCRIPTOR_HANDLE Offset( D3D12_CPU_DESCRIPTOR_HANDLE handle, UINT slot, UINT stride )
{
	return { handle.ptr + SIZE_T( slot ) * stride };
}
} // namespace

void CShaderAPIDX12::SetPixelBinding( uint32 slot, uint32 space, const PixelBindingDX12 &binding )
{
	Assert( space == 0 || space == DX12_PBR_REGISTER_SPACE || space == DX12_SCREENSPACE_REGISTER_SPACE );
	const uint32 bank = space == DX12_PBR_REGISTER_SPACE ? kSpace5 : space == DX12_SCREENSPACE_REGISTER_SPACE ? kSpace6 :
	                                                                                                            0;
	Assert( slot < ( bank == kSpace5 ? DX12_PBR_TABLE_COUNT : bank == kSpace6 ? DX12_SCREENSPACE_TABLE_COUNT :
	                                                                            16u ) );
	m_PixelBindingMasks[bank] |= 1u << slot;
	auto &last = m_PixelBindings[bank][slot];
	if ( last.texture != binding.texture || !SameView( last.view, binding.view ) || last.buffer.buffer != binding.buffer.buffer ||
	    last.buffer.firstElement != binding.buffer.firstElement || last.buffer.elementCount != binding.buffer.elementCount )
	{
		last = binding;
		++m_nPixelBindingRevision;
	}
}

void CShaderAPIDX12::BindPixelTexture( uint32 slot, uint32 space, ITexture *texture, const TextureViewDX12 &view )
{
	SetPixelBinding( slot, space, { texture, view } );
}

void CShaderAPIDX12::BindPixelSceneTexture( uint32 slot, uint32 space, CUtlStringToken name, const TextureViewDX12 &view )
{
	TextureViewDX12 published;
	ITexture *texture = m_pMaterialHost->GetSceneTexture( name, published );
	BindPixelTexture( slot, space, texture, HasExplicitView( view ) ? view : published );
}

void CShaderAPIDX12::BindPixelSceneBuffer( uint32 slot, uint32 space, CUtlStringToken name )
{
	SetPixelBinding( slot, space, { nullptr, {}, m_pMaterialHost->GetSceneBuffer( name ) } );
}

bool CShaderAPIDX12::HasSceneTexture( CUtlStringToken name ) const
{
	TextureViewDX12 unused;
	return m_pMaterialHost->GetSceneTexture( name, unused ) != nullptr;
}

void CShaderAPIDX12::RememberSceneSrv( DescriptorRangeDX12 table, UINT slot, ID3D12Resource *resource,
    const D3D12_SHADER_RESOURCE_VIEW_DESC &view, D3D12_CPU_DESCRIPTOR_HANDLE source )
{
	// A shader-visible heap cannot be a descriptor-copy source. Preserve the original CPU descriptions once.
	if ( !slot )
	{
		m_nMaterialSceneBase = ( m_nMaterialSceneBase + 1 ) % ARRAYSIZE( m_MaterialSceneBase );
		m_MaterialSceneBase[m_nMaterialSceneBase].gpu = table.gpu;
	}
	auto &base = m_MaterialSceneBase[m_nMaterialSceneBase];
	Assert( base.gpu.ptr == table.gpu.ptr );
	base.slots[slot] = { resource, view, source };
}

bool CShaderAPIDX12::ResolvePixelBinding( const PixelBindingDX12 &input, const RenderTargetBindingDX12 &targets,
    ResolvedComputeViewDX12 &out )
{
	if ( input.texture )
	{
		if ( !m_pMaterialHost->ResolveTextureView( input.texture, input.view, false, out ) )
			return false;
	}
	else if ( input.buffer.buffer && !ResolveComputeBuffer( input.buffer, false, out ) )
		return false;
	if ( !out.resource )
		return true;

	auto state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	if ( out.resource == targets.depth )
	{
		const UINT plane = out.firstSubresource / ( out.arrayStride * out.arrayCount );
		if ( !( static_cast<UINT>( m_DepthAccess ) & ( 1u << plane ) ) )
			return false;
		state |= D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	}
	else
		for ( int i = 0; i < targets.colorCount; ++i )
			if ( out.resource == targets.colors[i] )
				return false;

	for ( UINT a = 0; a < out.arrayCount; ++a )
		for ( UINT m = 0; m < out.mipCount; ++m )
		{
			const UINT sub = out.firstSubresource + a * out.arrayStride + m;
			if ( ( out.states[sub] & state ) != state )
			{
				CResourceStateRefDX12( out.resource, sub, out.states[sub] ).Transition( *m_pDevice->CommandList(), state );
				if ( out.sampledStateValid )
					*out.sampledStateValid = false;
			}
		}
	return true;
}

bool CShaderAPIDX12::PrepareMaterialSceneBindings( const ShaderRecordDX12 *shader, const RenderTargetBindingDX12 &targets,
    CPipelineCacheDX12::BindingInputDX12 &input )
{
	const uint32 projectedMask = shader ? shader->projectedSceneMask : 0;
	const bool sceneInputs = shader && m_nSceneInputRevision;
	const bool reflected = sceneInputs && shader->hasSceneSrvs;
	const bool constants = sceneInputs && shader->hasSceneConstants;
	if ( !reflected && !constants && !projectedMask &&
	    !( m_PixelBindingMasks[0] | m_PixelBindingMasks[kSpace5] | m_PixelBindingMasks[kSpace6] ) )
		return true;

	const uint64 fence = input.retireFence;
	for ( uint32 pending = m_PixelBindingMasks[0]; pending; pending &= pending - 1 )
	{
		unsigned long slot;
		_BitScanForward( &slot, pending );
		ResolvedComputeViewDX12 view;
		if ( !ResolvePixelBinding( m_PixelBindings[0][slot], targets, view ) )
			return false;
		input.textures[slot] = view.resource;
		input.srvSources[slot] = view.resource ? D3D12_CPU_DESCRIPTOR_HANDLE{} : m_DrawBindingNull;
		if ( view.resource )
		{
			input.srvDescs[slot] = view.srv;
			m_pDevice->RetainResource( view.resource );
		}
		input.texturesUnchanged = m_bTextureSetValid = false;
		m_nDrawBindingMask |= 1u << slot;
	}

	const auto merge = [&]( uint32 bank, uint32 count, DescriptorRangeDX12 &table )
	{
		uint32 mask = m_PixelBindingMasks[bank];
		const bool projected = bank == kSpace5;
		const bool authored = projected ? projectedMask != 0 : reflected;
		const uint32 authoredSpace = projected ? DX12_PBR_REGISTER_SPACE : DX12_SCREENSPACE_REGISTER_SPACE;
		const uint64 keyMasks = mask | ( projected ? uint64( projectedMask ) << 32 : 0 );
		if ( !mask && !authored )
			return true;
		const auto generation = m_Pipeline.ResourceHeapGeneration();
		const uint64 shaderIdentity = !projected && shader ? shader->identity : 0;
		const uint64 baseHandle = table.gpu.ptr;
		const uint64 drawEpoch = mask ? m_nPixelBindingRevision : 0;
		const uint32 hash = static_cast<uint32>( shaderIdentity ) ^
		    static_cast<uint32>( keyMasks ) ^ static_cast<uint32>( keyMasks >> 32 );
		auto &cache = m_PixelTableCache[bank - 1];
		auto &cached = cache[Mix32HashFunctor()( hash ) & ( ARRAYSIZE( cache ) - 1 )];
		if ( cached.shaderIdentity == shaderIdentity && cached.revision == m_nSceneInputRevision &&
		    cached.masks == keyMasks && cached.drawEpoch == drawEpoch )
		{
			// A miss on all published names has no heap, fence, or attachment dependency.
			if ( !cached.table.count )
				return true;
			if ( cached.textureEpoch == m_nTextureStateEpoch && cached.fence == fence && cached.base == baseHandle &&
			    cached.table.generation == generation && cached.dsv == targets.dsv.ptr )
			{
				table = cached.table;
				return true;
			}
		}
		const auto store = [&]( const DescriptorRangeDX12 &result )
		{
			cached = { shaderIdentity, m_nSceneInputRevision, m_nTextureStateEpoch, drawEpoch, fence,
			    baseHandle, keyMasks, targets.dsv.ptr, result };
		};

		const uint32 explicitMask = mask;
		struct PixelSrv
		{
			ID3D12Resource *resource;
			D3D12_SHADER_RESOURCE_VIEW_DESC srv;
		};
		PixelSrv resolved[DX12_PBR_TABLE_COUNT]; // Only the slots in mask are read.
		const auto resolve = [&]( UINT slot, const PixelBindingDX12 &binding )
		{
			ResolvedComputeViewDX12 view;
			if ( !ResolvePixelBinding( binding, targets, view ) )
				return false;
			resolved[slot] = { view.resource, view.srv };
			return true;
		};
		for ( UINT slot = 0; slot < count; ++slot )
			if ( ( explicitMask & ( 1u << slot ) ) && !resolve( slot, m_PixelBindings[bank][slot] ) )
				return false;
		if ( authored )
			for ( const auto &binding : shader->sceneResources )
			{
				if ( binding.space != authoredSpace || binding.byteSize || ( explicitMask & ( 1u << binding.slot ) ) )
					continue;
				PixelBindingDX12 published;
				if ( binding.buffer )
					published.buffer = m_pMaterialHost->GetSceneBuffer( binding.name );
				else
					published.texture = m_pMaterialHost->GetSceneTexture( binding.name, published.view );
				if ( projected || published.texture || published.buffer.buffer )
				{
					if ( !resolve( binding.slot, published ) )
						return false;
					mask |= 1u << binding.slot;
				}
			}
		if ( !mask )
		{
			// No published name contributes to this shader. Reuse the base table until the scene changes.
			store( {} );
			return true;
		}

		const MaterialSceneTableDX12 *base = nullptr;
		if ( table.gpu.ptr )
			for ( const auto &candidate : m_MaterialSceneBase )
				if ( candidate.gpu.ptr == table.gpu.ptr )
				{
					base = &candidate;
					break;
				}
		const auto combined = m_Pipeline.AllocateTransientResources( count, fence );
		if ( combined.count != count || combined.generation != generation )
			return false;
		auto *device = m_pDevice->NativeDevice();
		constexpr auto heap = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		const UINT stride = device->GetDescriptorHandleIncrementSize( heap );
		for ( UINT slot = 0; slot < count; ++slot )
		{
			const auto cpu = Offset( combined.cpu, slot, stride );
			if ( ( mask & ( 1u << slot ) ) && resolved[slot].resource )
			{
				const auto &view = resolved[slot];
				device->CreateShaderResourceView( view.resource, &view.srv, cpu );
				m_pDevice->RetainResource( view.resource );
			}
			else if ( base && !( mask & ( 1u << slot ) ) )
			{
				const auto &srv = base->slots[slot];
				if ( srv.source.ptr )
					device->CopyDescriptorsSimple( 1, cpu, srv.source, heap );
				else
					device->CreateShaderResourceView( srv.resource, &srv.view, cpu );
			}
			else if ( bank == kSpace6 )
			{
				const auto view = CPipelineCacheDX12::ScreenSpaceNullSrvDesc( slot );
				device->CreateShaderResourceView( nullptr, &view, cpu );
			}
			else if ( slot == DX12_PBR_T_LIGHTS )
			{
				D3D12_SHADER_RESOURCE_VIEW_DESC view{};
				view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
				view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				view.Buffer.StructureByteStride = sizeof( DX12ProjectedLightDesc );
				device->CreateShaderResourceView( nullptr, &view, cpu );
			}
			else
				device->CopyDescriptorsSimple( 1, cpu, m_Pipeline.NullShaderResourceView(), heap );
		}
		store( combined );
		table = combined;
		return true;
	};
	if ( !merge( kSpace5, DX12_PBR_TABLE_COUNT, input.pbrSpotsTable ) ||
	    !merge( kSpace6, DX12_SCREENSPACE_TABLE_COUNT, input.screenSpaceTable ) )
		return false;

	if ( constants )
	{
		D3D12_GPU_VIRTUAL_ADDRESS *addresses[] = { &input.screenSpaceView, &input.volumetricConstants,
		    &input.shadowSkyClipConstants, &input.sceneConstants };
		for ( const auto &binding : shader->sceneResources )
		{
			if ( !binding.byteSize )
				continue;
			auto &cache = m_SceneConstantCache[binding.slot];
			if ( cache.name != binding.name || cache.revision != m_nSceneInputRevision || cache.fence != fence )
			{
				uint32 size = 0;
				const void *bytes = m_pMaterialHost->GetSceneConstants( binding.name, size );
				D3D12_GPU_VIRTUAL_ADDRESS address = 0;
				if ( bytes && ( size != binding.byteSize || !m_Pipeline.UploadTransient( bytes, size, ( size + 255 ) & ~255u, 256, fence, address ) ) )
					return false;
				cache = { binding.name, m_nSceneInputRevision, fence, address };
			}
			if ( cache.address )
				*addresses[binding.slot] = cache.address;
		}
	}
	return true;
}
} // namespace shaderapidx12
