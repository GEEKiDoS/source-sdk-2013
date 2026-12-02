// Loads shader dictionaries and runs the shaderlib snapshot protocol on the recording owner.
#include "mod_core.h"

#include "filesystem.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/materialsystem_config.h"
#include "shaderapi/IShaderDevice.h"
#include "shaderapi/ishadershadow.h"
#include "../shaderapidx12/matsys_backend_dx12.h"
#include "shaderlib/BaseShader.h"
#include "texture_group_names.h"
#include "tier1/strtools.h"
#include "tier1/utlmap.h"

namespace materialsystem_mod
{
namespace
{
// Main-thread registry. Keys and values borrow shader DLL storage; clear them before unloading.
struct ShaderModule
{
	CSysModule *module;
	IShaderDLLInternal *shaders;
};

CUtlVector<ShaderModule> s_ShaderModules;
CUtlMap<const char *, IShader *> s_Shaders( CaselessStringLessThan );
int s_BaseModuleCount = 0;
CShaderSystem s_ShaderSystem;
CShaderInit s_ShaderInit;

void RegisterShaders( IShaderDLLInternal &dll )
{
	const int count = dll.ShaderCount();
	for ( int i = 0; i < count; ++i )
	{
		IShader *shader = dll.GetShader( i );
		// Later GAMEBIN DLLs may intentionally override base shaders, as in the SDK runtime.
		s_Shaders.InsertOrReplace( shader->GetName(), shader );
	}
}

bool LoadShaderModule( const char *name, CreateInterfaceFn factory, bool gameShader = false )
{
	CSysModule *module = g_pFullFileSystem->LoadModule( name, nullptr, !gameShader );
	if ( module )
	{
		const CreateInterfaceFn create = ModuleFactory( module );
		auto *shaders = create ? static_cast<IShaderDLLInternal *>( create( kShaderDLLVersion, nullptr ) ) : nullptr;
		if ( shaders )
		{
			if ( shaders->Connect( factory, false ) )
			{
				s_ShaderModules.AddToTail( { module, shaders } );
				RegisterShaders( *shaders );
				return true;
			}
			shaders->Disconnect( false );
		}
		g_pFullFileSystem->UnloadModule( module );
	}
	Warning( "MaterialSystem: could not connect shader DLL '%s'\n", name );
	return false;
}

bool LoadGameShader( const char *name, CreateInterfaceFn factory )
{
	char path[MAX_PATH];
	// An executable add-on must resolve to a loose file under GAMEBIN, never a VPK or DLL-search-path fallback.
	PathTypeQuery_t type;
	return g_pFullFileSystem->RelativePathToFullPath( name, "GAMEBIN", path, sizeof( path ), FILTER_CULLPACK, &type ) &&
	    !IS_PACKFILE( type ) && LoadShaderModule( path, factory, true );
}

void UnloadShaderModulesFrom( int first )
{
	s_Shaders.RemoveAll();
	for ( int i = s_ShaderModules.Count(); i-- > first; )
	{
		const ShaderModule &module = s_ShaderModules[i];
		module.shaders->Disconnect( false );
		g_pFullFileSystem->UnloadModule( module.module );
	}
	s_ShaderModules.SetCountNonDestructively( first );
	for ( const ShaderModule &module : s_ShaderModules )
		RegisterShaders( *module.shaders );
}

// Shaderlib's modulation indices and the minimum context array size it receives before the pass count is known.
constexpr int kColor = 0x01, kAlpha = 0x02, kFlashlight = 0x04, kBakedLighting = 0x08, kEditor = 0x10;
constexpr int kShaderContextSlots = 4;

// Only the recording owner executes shader entry points. The active pass list is borrowed for that call.
class CShaderPassScope
{
public:
	explicit CShaderPassScope( MaterialSnapshotSet &variant, const GroupCount *groups = nullptr ) :
		m_Variant( variant ), m_Groups( groups ), m_Previous( s_Current )
	{
		s_Current = this;
	}

	~CShaderPassScope() { s_Current = m_Previous; }

	static CShaderPassScope *s_Current;
	MaterialSnapshotSet &m_Variant;
	const GroupCount *m_Groups;
	int m_NextPass = 0;

private:
	CShaderPassScope *m_Previous;
};

CShaderPassScope *CShaderPassScope::s_Current = nullptr;
} // namespace

IShaderSystem &ShaderSystemInterface()
{
	return s_ShaderSystem;
}

bool InitShaders( CreateInterfaceFn factory )
{
	Assert( s_ShaderModules.IsEmpty() );
	const char *base[] = {
	    "stdshader_dbg.dll", "stdshader_dx6.dll", "stdshader_dx7.dll", "stdshader_dx8.dll", "stdshader_dx9.dll" };
	for ( const char *name : base )
	{
		if ( !LoadShaderModule( name, factory ) )
		{
			ShutdownShaders();
			return false;
		}
	}

	char native[MAX_PATH];
	V_snprintf( native, sizeof( native ), "%s.dll", HardwareCaps().GetShaderDLLName() );
	if ( !LoadShaderModule( native, factory ) )
	{
		ShutdownShaders();
		return false;
	}
	s_BaseModuleCount = s_ShaderModules.Count();
	return true;
}

void ShutdownShaders()
{
	// The material registry and its per-pass contexts must already be retired.
	UnloadShaderModulesFrom( 0 );
	s_BaseModuleCount = 0;
}

bool LoadModShaders( CreateInterfaceFn factory )
{
	Assert( s_ShaderModules.Count() == s_BaseModuleCount );
	char name[MAX_PATH];
	constexpr char kGameShaders[] = "game_shader_generic_l4d2.dll";
	bool loadedGameShaders = false;
	const int dxLevel = HardwareCaps().GetMaxDXSupportLevel() / 10;
	for ( int i = 6; i <= dxLevel; ++i )
	{
		V_snprintf( name, sizeof( name ), "game_shader_dx%d.dll", i );
		LoadGameShader( name, factory );
	}

	FileFindHandle_t find = FILESYSTEM_INVALID_FIND_HANDLE;
	for ( const char *file = g_pFullFileSystem->FindFirstEx( "game_shader_generic*.dll", "GAMEBIN", &find ); file;
	    file = g_pFullFileSystem->FindNext( find ) )
	{
		if ( g_pFullFileSystem->FindIsDirectory( find ) )
			continue;
		const bool required = !V_stricmp( file, kGameShaders );
		const bool loaded = LoadGameShader( file, factory );
		loadedGameShaders |= required && loaded;
	}
	if ( find != FILESYSTEM_INVALID_FIND_HANDLE )
		g_pFullFileSystem->FindClose( find );

	if ( !loadedGameShaders )
	{
		Warning( "MaterialSystem: required game shader DLL '%s' was not loaded from GAMEBIN\n", kGameShaders );
		UnloadModShaders();
	}
	return loadedGameShaders;
}

void UnloadModShaders()
{
	// No retained material may reference these shaders when a mod shuts down.
	if ( s_ShaderModules.Count() != s_BaseModuleCount )
		UnloadShaderModulesFrom( s_BaseModuleCount );
}

IShader *FindShader( const char *name )
{
	const int index = s_Shaders.Find( name );
	return index != s_Shaders.InvalidIndex() ? s_Shaders[index] : nullptr;
}

int CMaterialSystem::ShaderCount() const
{
	return s_Shaders.Count();
}

int CMaterialSystem::GetShaders( int first, int maxCount, IShader **list ) const
{
	if ( first < 0 || first >= ShaderCount() || maxCount <= 0 )
		return 0;
	const int count = MIN( maxCount, ShaderCount() - first );
	if ( list )
	{
		int index = s_Shaders.FirstInorder();
		for ( int i = 0; i < first; ++i )
			index = s_Shaders.NextInorder( index );
		for ( int i = 0; i < count; ++i, index = s_Shaders.NextInorder( index ) )
			list[i] = s_Shaders[index];
	}
	return count;
}

int CMaterialSystem::ShaderFlagCount() const
{
	return MaterialFlagCount();
}

const char *CMaterialSystem::ShaderFlagName( int index ) const
{
	return MaterialFlagName( index );
}

void CMaterialSystem::GetShaderFallback( const char *name, char *fallback, int size )
{
	// Shipped game shaders inspect params even for editor queries; pass initialized defaults, not nullptr.
	CUtlVectorFixedGrowable<IShader *, 8> seen;
	CUtlVectorFixedGrowable<IMaterialVar *, 32> params;
	IShader *shader = name ? FindShader( name ) : nullptr;
	while ( shader )
	{
		if ( seen.HasElement( shader ) )
			break;
		seen.AddToTail( shader );
		params.SetCount( shader->GetNumParams() );
		for ( int i = 0; i < params.Count(); ++i )
		{
			params[i] = new CMaterialVar( nullptr, shader->GetParamName( i ) );
			if ( i <= FLAGS_DEFINED2 )
				params[i]->SetIntValue( 0 );
		}
		InitMaterialShaderParams( *shader, params.Base(), shader->GetName() );
		for ( int i = 0; i < params.Count(); ++i )
			SetMaterialShaderDefault( *shader, i, *params[i] );

		const char *next = shader->GetFallbackShader( params.Base() );
		const bool hasFallback = next && *next;
		IShader *resolved = hasFallback ? FindShader( next ) : shader;
		for ( IMaterialVar *param : params )
			delete static_cast<CMaterialVar *>( param );
		if ( !hasFallback )
		{
			V_strncpy( fallback, resolved->GetName(), size );
			return;
		}
		shader = resolved;
	}
	V_strncpy( fallback, "Wireframe", size );
}

void InitMaterialShaderParams( IShader &shader, IMaterialVar **params, const char *materialName )
{
	shader.InitShaderParams( params, materialName );
}

void InitMaterialShaderInstance( IShader &shader, IMaterialVar **params, const char *materialName,
    const char *textureGroup )
{
	shader.InitShaderInstance( params, &s_ShaderInit, materialName, textureGroup );
}

void CShaderInit::LoadTexture( IMaterialVar *var, const char *group, int flags )
{
	if ( var->IsTexture() )
		return;
	ITexture *texture = nullptr;
	if ( var->GetType() == MATERIAL_VAR_TYPE_STRING )
	{
		const char *name = var->GetStringValue();
		if ( name[0] == '/' || name[0] == '\\' )
			++name;
		texture = MaterialSystem().FindTexture( name, group, false, flags );
	}
	var->SetTextureValue( texture ? texture : &ErrorTexture() );
}

void CShaderInit::LoadBumpMap( IMaterialVar *var, const char *group )
{
	LoadTexture( var, group );
}

void CShaderInit::LoadCubeMap( IMaterialVar **params, IMaterialVar *var, int flags )
{
	if ( var->GetType() == MATERIAL_VAR_TYPE_STRING )
	{
		const char *name = var->GetStringValue();
		if ( !V_stricmp( name, "env_cubemap" ) )
		{
			SetMaterialVarLocalCubemap( *var );
			params[FLAGS2]->SetIntValue( params[FLAGS2]->GetIntValue() | MATERIAL_VAR2_USES_ENV_CUBEMAP );
			return;
		}
		if ( HardwareCaps().GetHDRType() != HDR_TYPE_NONE )
		{
			char hdrName[MATERIAL_MAX_PATH];
			V_snprintf( hdrName, sizeof( hdrName ), "%s.hdr", name );
			ITexture *texture = MaterialSystem().FindTexture( hdrName, TEXTURE_GROUP_CUBE_MAP, false, flags );
			var->SetTextureValue( texture ? texture : &ErrorTexture() );
			return;
		}
	}
	LoadTexture( var, TEXTURE_GROUP_CUBE_MAP, flags );
}

ShaderAPITextureHandle_t CShaderSystem::GetShaderAPITextureBindHandle( ITexture *texture, int frame, int channel )
{
	return TextureHandle( texture, frame, channel );
}

void CShaderSystem::BindTexture( Sampler_t sampler, ITexture *texture, int frame )
{
	if ( texture )
		g_pShaderAPI->BindTexture( sampler, TextureHandle( texture, frame ) );
}

void CShaderSystem::BindTexture( Sampler_t first, Sampler_t second, ITexture *texture, int frame )
{
	if ( !texture )
		return;
	g_pShaderAPI->BindTexture( first, TextureHandle( texture, frame ) );
	if ( static_cast<int>( second ) != -1 )
		g_pShaderAPI->BindTexture( second, TextureHandle( texture, frame, 1 ) );
}

void CShaderSystem::TakeSnapshot()
{
	CShaderPassScope *scope = CShaderPassScope::s_Current;
	Assert( scope );
	if ( HardwareCaps().SupportsPixelShaders_2_b() )
	{
		g_pShaderShadow->EnableTexture( SHADER_SAMPLER15, true );
		g_pShaderShadow->EnableSRGBRead( SHADER_SAMPLER15, true );
	}
	scope->m_Variant.snapshots.AddToTail( g_pShaderAPI->TakeSnapshot() );
}

void CShaderSystem::DrawSnapshot( bool draw )
{
	CShaderPassScope *scope = CShaderPassScope::s_Current;
	Assert( scope );
	const auto &snapshots = scope->m_Variant.snapshots;
	const int pass = scope->m_NextPass;
	Assert( pass < snapshots.Count() );
	if ( pass >= snapshots.Count() )
		return;
	if ( draw )
	{
		if ( scope->m_Groups )
		{
			if ( TextureBackend().IsComputeSnapshot( snapshots[pass] ) )
				TextureBackend().DispatchMaterialPass( *scope->m_Groups );
		}
		else
			g_pShaderAPI->RenderPass( pass, snapshots.Count() );
	}
	if ( !scope->m_Groups )
		g_pShaderAPI->InvalidateDelayedShaderConstants();
	if ( ++scope->m_NextPass < snapshots.Count() )
		g_pShaderAPI->BeginPass( snapshots[scope->m_NextPass] );
}

bool CShaderSystem::IsUsingGraphics() const
{
	return g_pShaderDevice && g_pShaderDevice->IsUsingGraphics();
}

bool CShaderSystem::CanUseEditorMaterials() const
{
	return MaterialSystem().InEditorMode();
}

bool BuildMaterialSnapshots( IMaterial &material, IShader &shader )
{
	MaterialPasses &passes = ReplayMaterialPasses( material );
	Assert( passes.variants.IsEmpty() );
	passes.shader = &shader;
	// Static shader writes publish to both banks during the material's exclusive precache transaction.
	IMaterialVar **params = material.GetShaderParams();
	float color[3];
	params[COLOR]->GetVecValue( color, 3 );
	const float alpha = params[ALPHA]->GetFloatValue();
	const int flags2 = params[FLAGS2]->GetIntValue();

	int supported = kColor | kAlpha;
	if ( g_config.SupportFlashlight() )
		supported |= kFlashlight;
	if ( flags2 & MATERIAL_VAR2_NEEDS_BAKED_LIGHTING_SNAPSHOTS )
		supported |= kBakedLighting;
	if ( s_ShaderSystem.CanUseEditorMaterials() )
		supported |= kEditor;
	passes.variants.SetCount( supported + 1 );
	CUtlVectorFixedGrowable<StateSnapshot_t, 8> geometrySnapshots;

	constexpr int modulationFlags = MATERIAL_VAR2_USE_FLASHLIGHT | MATERIAL_VAR2_USE_FIXED_FUNCTION_BAKED_LIGHTING |
	    MATERIAL_VAR2_USE_EDITOR;
	for ( int mod = 0; mod < passes.variants.Count(); ++mod )
	{
		if ( mod & ~supported )
			continue;
		const float tint = mod & kColor ? 0.5f : 1.0f;
		params[COLOR]->SetVecValue( tint, tint, tint );
		params[ALPHA]->SetFloatValue( mod & kAlpha ? 0.5f : 1.0f );
		params[FLAGS2]->SetIntValue( ( params[FLAGS2]->GetIntValue() & ~modulationFlags ) |
		    ( mod & kFlashlight ? MATERIAL_VAR2_USE_FLASHLIGHT : 0 ) |
		    ( mod & kBakedLighting ? MATERIAL_VAR2_USE_FIXED_FUNCTION_BAKED_LIGHTING : 0 ) |
		    ( mod & kEditor ? MATERIAL_VAR2_USE_EDITOR : 0 ) );

		MaterialSnapshotSet &variant = passes.variants[mod];
		CShaderPassScope scope( variant );
		CBasePerMaterialContextData *contexts[kShaderContextSlots] = {};
		shader.DrawElements( params, mod, g_pShaderShadow, nullptr, VERTEX_COMPRESSION_NONE, contexts );
		if ( variant.snapshots.IsEmpty() )
		{
			for ( CBasePerMaterialContextData *context : contexts )
				delete context;
			continue;
		}
		const int slots = MAX( kShaderContextSlots, variant.snapshots.Count() );
		variant.contexts.AddMultipleToTail( kShaderContextSlots, contexts );
		for ( int i = kShaderContextSlots; i < slots; ++i )
			variant.contexts.AddToTail( nullptr );
		if ( !( mod & ( kColor | kAlpha ) ) )
			geometrySnapshots.AddMultipleToTail( variant.snapshots.Count(), variant.snapshots.Base() );
	}

	params[COLOR]->SetVecValue( color, 3 );
	params[ALPHA]->SetFloatValue( alpha );
	// Preserve flags set by snapshotting (e.g. vertex ID); restore only the temporary modulation bits.
	params[FLAGS2]->SetIntValue( ( params[FLAGS2]->GetIntValue() & ~modulationFlags ) | ( flags2 & modulationFlags ) );

	const auto &opaque = passes.variants[0].snapshots;
	if ( opaque.IsEmpty() )
		return false;
	passes.translucent = g_pShaderAPI->IsTranslucent( opaque[0] );
	passes.alphaTested = g_pShaderAPI->IsAlphaTested( opaque[0] );
	const int count = geometrySnapshots.Count();
	StateSnapshot_t *ids = geometrySnapshots.Base();
	passes.vertexFormat = g_pShaderAPI->ComputeVertexFormat( count, ids );
	passes.vertexUsage = g_pShaderAPI->ComputeVertexUsage( count, ids );
	passes.morphFormat = g_pShaderAPI->ComputeMorphFormat( count, ids );
	return true;
}

void DrawMaterialPasses( IMaterial &material, VertexCompressionType_t compression )
{
	MaterialPasses &passes = ReplayMaterialPasses( material );
	if ( passes.variants.IsEmpty() )
		return;
	IMaterialVar **params = ReplayMaterialParams( material );
	const int flags = params[FLAGS]->GetIntValue();
	if ( flags & MATERIAL_VAR_NO_DRAW )
		return;
	IShaderAPI &api = *g_pShaderAPI;
	IShaderDynamicAPI &dynamic = DynamicAPI();
	api.InvalidateDelayedShaderConstants();
	dynamic.SetDefaultState();
	const int mod = passes.shader->ComputeModulationFlags( params, &dynamic );
	if ( !passes.variants.IsValidIndex( mod ) )
		return;
	MaterialSnapshotSet &variant = passes.variants[mod];
	if ( variant.snapshots.IsEmpty() )
		return;

	if ( ( flags & MATERIAL_VAR_MODEL ) || ( dynamic.GetCurrentNumBones() > 0 && ( params[FLAGS2]->GetIntValue() & MATERIAL_VAR2_SUPPORTS_HW_SKINNING ) ) )
		api.SetSkinningMatrices();
	if ( flags & MATERIAL_VAR_FLAT )
		api.ShadeMode( SHADER_FLAT );

	for ( CBasePerMaterialContextData *context : variant.contexts )
	{
		if ( context && context->m_nVarChangeID != passes.varChangeID )
		{
			context->m_nVarChangeID = passes.varChangeID;
			context->m_bMaterialVarsChanged = true;
		}
	}

	CShaderPassScope scope( variant );
	api.BeginPass( variant.snapshots[0] );
	passes.shader->DrawElements( params, mod, nullptr, &dynamic, compression, variant.contexts.Base() );
	api.ForceDepthFuncEquals( false );
}

void DispatchMaterialPasses( IMaterial &material, GroupCount groups )
{
	MaterialPasses &passes = ReplayMaterialPasses( material );
	if ( passes.variants.IsEmpty() )
		return;
	MaterialSnapshotSet &variant = passes.variants[0];
	IMaterialVar **params = ReplayMaterialParams( material );
	if ( ( params[FLAGS]->GetIntValue() & MATERIAL_VAR_NO_DRAW ) || variant.snapshots.IsEmpty() ||
		!TextureBackend().IsComputeSnapshot( variant.snapshots[0] ) )
		return;
	for ( CBasePerMaterialContextData *context : variant.contexts )
	{
		if ( context && context->m_nVarChangeID != passes.varChangeID )
		{
			context->m_nVarChangeID = passes.varChangeID;
			context->m_bMaterialVarsChanged = true;
		}
	}
	CShaderPassScope scope( variant, &groups );
	g_pShaderAPI->BeginPass( variant.snapshots[0] );
	passes.shader->DrawElements( params, 0, nullptr, &DynamicAPI(), VERTEX_COMPRESSION_NONE, variant.contexts.Base() );
}
} // namespace materialsystem_mod
