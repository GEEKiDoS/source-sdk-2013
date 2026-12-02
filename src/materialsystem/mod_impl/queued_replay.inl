// Lower each sealed tag to the immediate context, in FIFO order.
void ReplayGeometryPacket( const PacketHeader &header, CMatRenderContext &context );

void ReplayPacket( const PacketHeader &header, void *immediate )
{
	auto &context = *static_cast<CMatRenderContext *>( immediate );
	switch ( header.tag )
	{
#define Q_VALUE( tag, method, type, field ) \
	case Tag::tag: context.method( Read<type>( header ) ); break;
#define Q_ARG( tag, method, type ) Q_VALUE( tag, method, type, unused )
#define Q_EMPTY( tag, method ) \
	case Tag::tag: context.method(); break;
#include "queued_setters.inl"
#undef Q_EMPTY
#undef Q_ARG
#undef Q_VALUE
	case Tag::BeginFrame: ReplayBeginFrame( Read<packet::Float>( header ).value ); break;
	case Tag::EndFrame: ReplayEndFrame(); break;
	case Tag::Present: ReplayPresent(); break;
	case Tag::BeginRender: context.BeginRender(); break;
	case Tag::EndRender: context.EndRender(); break;
	case Tag::Flush: context.Flush( Read<bool>( header ) ); break;
	case Tag::GeometryReplay: context.SetGeometryReplay( Read<GeometryReplayDX12>( header ) ); break;
	case Tag::GeometryReplayObject: context.SetGeometryReplayObject( Read<uint32>( header ) ); break;
	case Tag::FrameMotion: context.PublishFrameMotion( Read<FrameMotionDX12>( header ) ); break;
	case Tag::BeginSceneView: context.BeginSceneView(); break;
	case Tag::EndSceneView: context.EndSceneView(); break;
	case Tag::ForwardInputs: context.SetForwardInputs( Read<ForwardInputsDX12>( header ) ); break;
	case Tag::PostSceneOutput: context.SetPostSceneOutput( Read<ITexture *>( header ) ); break;
	case Tag::ProjectedLights:
	{
		const auto &packet = Read<ProjectedLightsHeader>( header );
		context.SetProjectedLights( reinterpret_cast<const ProjectedLightDX12 *>( &packet + 1 ), packet.count );
		break;
	}
	case Tag::BeginSceneContacts:
	{
		const auto &contacts = Read<packet::SceneContacts>( header );
		context.BeginSceneContacts( contacts.viewModel, contacts.reuseDepth );
		break;
	}
	case Tag::EndSceneContacts:
		context.EndSceneContacts();
		break;
	case Tag::EndSceneViewModelContacts:
		context.EndSceneViewModelContacts();
		break;
	case Tag::DrawSceneBounce:
		context.DrawSceneBounce( Read<bool>( header ) );
		break;
	case Tag::SceneSSR: context.DispatchSceneSSR(); break;
	case Tag::BeginSceneWaterSSR: context.BeginSceneWaterSSR( Read<ITexture *>( header ) ); break;
	case Tag::EndSceneWaterSSR: context.EndSceneWaterSSR(); break;
	case Tag::BeginSceneVolumetrics:
		context.BeginSceneVolumetrics( Read<DX12VolumetricSettings>( header ) );
		break;
	case Tag::DrawSceneVolumetrics: context.DrawSceneVolumetrics(); break;
	case Tag::DispatchCompute:
	{
		const auto &packet = Read<packet::DispatchCompute>( header );
		const auto *srvs = reinterpret_cast<const ComputeView *>( &packet + 1 );
		const auto *uavs = srvs + packet.srvCount;
		context.Dispatch( packet.shader, { srvs, uavs, packet.srvCount, packet.uavCount },
			{ uavs + packet.uavCount, packet.constantBytes }, packet.groups );
		break;
	}
	case Tag::DispatchMaterial:
	{
		const auto &p = Read<packet::DispatchMaterial>( header );
		ContextAccess::DispatchResolved( p.material, p.groups );
		break;
	}
	case Tag::PassState: context.SetPassState( Read<RenderPassStateDX12>( header ) ); break;
	case Tag::DepthFuncOverride:
	{
		const auto &p = Read<packet::DepthFuncOverride>( header );
		context.OverrideDepthFunc( p.enable, p.func );
		break;
	}
	case Tag::DepthAttachment:
	{
		const auto &p = Read<packet::DepthAttachment>( header );
		context.SetDepthAttachment( p.texture, p.access );
		break;
	}
	case Tag::ClearDepthRect:
	{
		const auto &p = Read<packet::ClearDepthRect>( header );
		context.ClearDepthRect( p.rect, p.depth );
		break;
	}
	case Tag::SceneTexture:
	{
		const auto &p = Read<packet::SceneTexture>( header );
		context.SetSceneTextureView( p.name, p.texture, p.view );
		break;
	}
	case Tag::SceneBuffer:
	{
		const auto &p = Read<packet::SceneBuffer>( header );
		context.SetSceneBuffer( p.name, p.view );
		break;
	}
	case Tag::SceneConstants:
	{
		const auto &p = Read<packet::SceneConstants>( header );
		context.SetSceneConstants( p.name, &p + 1, p.size );
		break;
	}
	case Tag::NativeStencilOverride:
	{
		const auto &p = Read<packet::NativeStencilOverride>( header );
		context.OverrideStencil( p.enabled ? &p.state : nullptr );
		break;
	}
	case Tag::ExternalCommand:
	{
		const auto &p = Read<packet::ExternalCommand>( header );
		const auto *textures = reinterpret_cast<const ExternalTextureDX12 *>( &p + 1 );
		context.ExternalCommand( p.callback, textures, p.count, textures + p.count, p.size );
		break;
	}
	case Tag::PollQuery:
		context.OcclusionQuery_GetNumPixelsRendered( Read<OcclusionQueryObjectHandle_t>( header ) );
		break;
	case Tag::Invoke:
	{
		CFunctor *functor = Read<packet::Invoke>( header ).functor;
		( *functor )();
		functor->Release();
		break;
	}
	case Tag::BindMaterial:
		ContextAccess::BindResolved( context, Read<packet::Bind>( header ).material, nullptr );
		break;
	case Tag::MaterialVarDelta: ReplayMaterialVarDelta( Read<packet::MaterialVarDelta>( header ) ); break;
	case Tag::BindTexture:
	{
		const auto &p = Read<packet::Texture>( header );
		if ( p.index )
			context.BindLightmapTexture( p.texture );
		else
			context.BindLocalCubemap( p.texture );
		break;
	}
	case Tag::BindLightmapPage: context.BindLightmapPage( Read<int>( header ) ); break;
	case Tag::FrameBufferCopy:
	{
		const auto &p = Read<packet::Texture>( header );
		context.SetFrameBufferCopyTexture( p.texture, p.index );
		break;
	}
	case Tag::SetTarget:
	{
		const auto &p = Read<packet::Texture>( header );
		context.SetRenderTargetEx( p.index, p.texture );
		break;
	}
	case Tag::PushTargets:
	{
		const auto &p = Read<packet::Targets>( header );
		const auto &r = p.viewport;
		if ( p.explicitViewport )
			context.PushRenderTargetAndViewport( p.color, p.depth, r.x, r.y, r.w, r.h );
		else
			context.PushRenderTargetAndViewport();
		break;
	}
	case Tag::PopTargets: context.PopRenderTargetAndViewport(); break;
	case Tag::Viewport:
	{
		const auto &p = Read<packet::Rect>( header );
		context.Viewport( p.x, p.y, p.w, p.h );
		break;
	}
	case Tag::DepthRange:
	{
		const auto &p = Read<packet::Range>( header );
		context.DepthRange( p.min, p.max );
		break;
	}
	case Tag::CopyTargetToTexture:
	case Tag::CopyTextureToTarget:
	{
		const auto &p = Read<packet::CopyTarget>( header );
		const auto &s = p.source;
		const auto &d = p.destination;
		Rect_t source{ s.x, s.y, s.w, s.h }, destination{ d.x, d.y, d.w, d.h };
		Rect_t *src = p.hasSource ? &source : nullptr;
		Rect_t *dst = p.hasDestination ? &destination : nullptr;
		if ( header.tag == Tag::CopyTargetToTexture )
			context.CopyRenderTargetToTextureEx( p.texture, p.index, src, dst );
		else
			context.CopyTextureToRenderTargetEx( p.index, p.texture, src, dst );
		break;
	}
	case Tag::Clear:
	{
		const auto &p = Read<packet::Clear>( header );
		if ( p.obeyStencil )
			context.ClearBuffersObeyStencilEx( p.color, p.alpha, p.depth );
		else
			context.ClearBuffers( p.color, p.depth, p.stencil );
		break;
	}
	case Tag::ClearColor:
	{
		const auto &c = Read<packet::Color>( header ).rgba;
		context.ClearColor4ub( c[0], c[1], c[2], c[3] );
		break;
	}
	case Tag::ClearStencilRect:
	{
		const auto &p = Read<StencilRect>( header );
		context.ClearStencilBufferRectangle( p.x0, p.y0, p.x1, p.y1, p.value );
		break;
	}
	case Tag::PushMatrix: context.PushMatrix(); break;
	case Tag::PopMatrix: context.PopMatrix(); break;
	case Tag::LoadMatrix: context.LoadMatrix( Read<VMatrix>( header ) ); break;
	case Tag::MultMatrix: context.MultMatrix( Read<VMatrix>( header ) ); break;
	case Tag::MultMatrixLocal: context.MultMatrixLocal( Read<VMatrix>( header ) ); break;
	case Tag::LoadIdentity: context.LoadIdentity(); break;
	case Tag::LoadBoneMatrix:
	{
		const auto &p = Read<BoneMatrix>( header );
		context.LoadBoneMatrix( p.bone, p.value );
		break;
	}
	case Tag::ClipTransform: context.UserClipTransform( Read<VMatrix>( header ) ); break;
	case Tag::PushClipPlane: context.PushCustomClipPlane( Read<ClipPlane>( header ).plane ); break;
	case Tag::PopClipPlane: context.PopCustomClipPlane(); break;
	case Tag::EnableClipping: context.EnableClipping( Read<bool>( header ) ); break;
	case Tag::FogColor:
	{
		const auto &c = Read<packet::Color>( header ).rgba;
		context.FogColor3ub( c[0], c[1], c[2] );
		break;
	}
	case Tag::AmbientLight:
	{
		const auto &v = Read<Vector>( header );
		context.SetAmbientLight( v.x, v.y, v.z );
		break;
	}
	case Tag::AmbientCube:
		context.SetAmbientLightCube( static_cast<Vector4D *>( const_cast<void *>( Read<FrameSpan>( header ).data ) ) );
		break;
	case Tag::LocalLight:
	{
		const auto &p = Read<packet::Light>( header );
		context.SetLight( p.index, *static_cast<const LightDesc_t *>( p.description.data ) );
		break;
	}
	case Tag::DisableLocalLights: context.DisableAllLocalLights(); break;
	case Tag::LightingOrigin: context.SetLightingOrigin( Read<Vector>( header ) ); break;
	case Tag::FlashlightState:
	{
		const auto &p = Read<packet::Flashlight>( header );
		VMatrix transform;
		memcpy( transform.Base(), p.worldToTexture.value, sizeof( p.worldToTexture ) );
		context.SetFlashlightStateEx( *static_cast<const FlashlightState_t *>( p.state.data ), transform,
		                              p.depthTexture );
		break;
	}
	case Tag::DepthOverride:
	case Tag::AlphaOverride:
	case Tag::ColorOverride:
	{
		const auto &p = Read<packet::Override>( header );
		if ( header.tag == Tag::DepthOverride )
			context.OverrideDepthEnable( p.enabled, p.value );
		else if ( header.tag == Tag::AlphaOverride )
			context.OverrideAlphaWriteEnable( p.enabled, p.value );
		else
			context.OverrideColorWriteEnable( p.enabled, p.value );
		break;
	}
	case Tag::Scissor:
	{
		const auto &p = Read<Scissor>( header );
		context.SetScissorRect( p.left, p.top, p.right, p.bottom, p.enabled );
		break;
	}
	case Tag::DepthBias:
	{
		const auto &p = Read<packet::Range>( header );
		context.SetShadowDepthBiasFactors( p.min, p.max );
		break;
	}
	case Tag::ResetToneMapping: context.ResetToneMappingScale( Read<float>( header ) ); break;
	case Tag::ToneMappingEnable:
	{
		const auto &p = Read<Tone>( header );
		ContextAccess::Logical( context ).m_ToneCurrent = p.current;
		context.SetToneMappingScaleLinear( p.scale );
		break;
	}
	case Tag::ToneMappingScale: context.SetToneMappingScaleLinear( Read<Vector>( header ) ); break;
	case Tag::IntParam:
	{
		const auto &p = Read<packet::IndexedInt>( header );
		context.SetIntRenderingParameter( p.index, p.value );
		break;
	}
	case Tag::FloatParam:
	{
		const auto &p = Read<packet::IndexedFloat>( header );
		context.SetFloatRenderingParameter( p.index, p.value );
		break;
	}
	case Tag::VectorParam:
	{
		const auto &p = Read<packet::IndexedVector>( header );
		context.SetVectorRenderingParameter( p.index, Vector( p.value[0], p.value[1], p.value[2] ) );
		break;
	}
	case Tag::PacifierTexture:
	{
		const auto &p = Read<TextureVector>( header );
		context.SetNonInteractivePacifierTexture( p.texture, p.value.x, p.value.y, p.value.z );
		break;
	}
	case Tag::TempFullscreenBuffer:
	{
		const auto &p = Read<packet::Texture>( header );
		context.SetNonInteractiveTempFullscreenBuffer( p.texture, static_cast<MaterialNonInteractiveMode_t>( p.index ) );
		break;
	}
	case Tag::FlexWeights:
	{
		const auto &p = Read<Weights>( header );
		context.SetFlexWeights( p.first, p.count, static_cast<const MorphWeight_t *>( p.values.data ) );
		break;
	}
	case Tag::PushDeformation:
		context.PushDeformation( static_cast<const DeformationBase_t *>( Read<FrameSpan>( header ).data ) );
		break;
	case Tag::PopDeformation: context.PopDeformation(); break;
	case Tag::BeginMarker:
	case Tag::SetMarker:
	case Tag::SyncToken:
	{
		const auto &p = Read<Marker>( header );
		if ( header.tag == Tag::BeginMarker )
			context.BeginPIXEvent( p.color, p.name );
		else if ( header.tag == Tag::SetMarker )
			context.SetPIXMarker( p.color, p.name );
		else
			context.SyncToken( p.name );
		break;
	}
	case Tag::Print: context.Printf( "%s", Read<const char *>( header ) ); break;
	case Tag::ColorCorrectionEnable:
		ContextAccess::Logical( context ).m_ColorCorrectionEnabled = Read<packet::Bool>( header ).value;
		[[fallthrough]];
	case Tag::ColorCorrectionWeight:
	case Tag::ResetColorCorrectionWeights:
	case Tag::ColorCorrectionResettable:
	case Tag::ColorCorrectionUpload: ReplayColorCorrectionPacket( header ); break;
	case Tag::UpdateLightmap:
	case Tag::BeginLightmapUpdates:
	case Tag::EndLightmapUpdates: ReplayLightmapPacket( header ); break;
	case Tag::TextureUpload: ReplayTextureUpload( Read<packet::TextureUpload>( header ) ); break;
	case Tag::MeshUnlock:
	case Tag::DrawMesh:
	case Tag::DrawMeshList:
	case Tag::SetMeshPrimitive:
	case Tag::SetFlexMesh:
	case Tag::SetColorMesh:
	case Tag::MeshMarkDrawn:
	case Tag::BindVertexBuffer:
	case Tag::BindIndexBuffer:
	case Tag::DrawBuffers:
	case Tag::BeginBatch:
	case Tag::BindBatch:
	case Tag::DrawBatch:
	case Tag::EndBatch: ReplayGeometryPacket( header, context ); break;
	default: Error( "MaterialSystem: unexpected material queue packet %u\n", static_cast<unsigned>( header.tag ) );
	}
}

void Replay( CFrameSlot &slot )
{
	if ( slot.HasPending() )
	{
		CReplayScope replay;
		slot.Consume( ReplayPacket, &replay.m_Context );
	}
}
