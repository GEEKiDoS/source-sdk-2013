// Own material identity, parameter banks and the mounted material dictionary.
#include "material_internal.h"
#include "../../common/studio_draw_dx12.h"

#include "ifilelist.h"
#include "materialsystem/IShader.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "texture_group_names.h"
#include "mod_core.h"
#include "mod_queue.h"
#include "shaderapi/ishaderapi.h"
#include "shaderlib/BaseShader.h"
#include "tier1/KeyValues.h"
#include "tier1/convar.h"
#include "tier1/utlbuffer.h"
#include "tier1/utldict.h"
#include "tier1/utlrbtree.h"
#include "tier1/utlstring.h"
#include "vstdlib/IKeyValuesSystem.h"
#include "vtf_reader.h"

#include <cmath>

namespace materialsystem_mod
{
namespace
{
constexpr MaterialHandle_t kInvalidMaterial = static_cast<MaterialHandle_t>( -1 );
constexpr int kMaxFallbacks = 32;
constexpr int kDefaultMappingSize = 64;

// Registration, invalidation and loading run on the main thread with replay drained.
uint64 s_MaterialVarGeneration;

class CMaterialEdit
{
public:
	CMaterialEdit() { BeginMaterialTransaction(); }

	~CMaterialEdit() { EndMaterialTransaction(); }

	void FlushBufferedPrimitives() const
	{
		if ( g_pShaderAPI )
			g_pShaderAPI->FlushBufferedPrimitives();
	}
};

void DeleteKeys( KeyValues *&keys )
{
	if ( keys )
		keys->deleteThis();
	keys = nullptr;
}

CMaterialVar &AsVar( IMaterialVar *var )
{
	return *static_cast<CMaterialVar *>( var );
}

void ClearVars( CUtlVector<IMaterialVar *> &vars )
{
	for ( IMaterialVar *var : vars )
		IMaterialVar::Destroy( var );
	vars.RemoveAll();
}

int ParamIndex( const CUtlVector<IMaterialVar *> &vars, const char *name )
{
	for ( int i = vars.Count(); i-- > 0; )
	{
		if ( !V_stricmp( vars[i]->GetName(), name ) )
			return i;
	}
	return -1;
}

IMaterialVar *Param( const CUtlVector<IMaterialVar *> &vars, int index )
{
	return index >= 0 ? vars[index] : nullptr;
}

VmtCaps CurrentVmtCaps()
{
	const auto &hw = HardwareCaps();
	const ConVarRef gpuLevel( "gpu_level", true );
	const ConVarRef lowFill( "mat_reduceparticles", true );
	return { hw.GetDXSupportLevel(),        gpuLevel.IsValid() ? gpuLevel.GetInt() : 3,
	         hw.SupportsPixelShaders_2_b(), hw.GetHDRType() != HDR_TYPE_NONE,
	         hw.UsesSRGBCorrectBlending(),  lowFill.IsValid() && lowFill.GetBool() };
}

bool MatchesReloadFilter( const char *name, const char *filter )
{
	if ( !filter || !*filter )
		return true;
	for ( const char *term = filter; term; )
	{
		const char *end = strchr( term, '*' );
		const size_t len = end ? static_cast<size_t>( end - term ) : strlen( term );
		if ( len )
		{
			for ( const char *s = name; *s; ++s )
			{
				if ( !V_strnicmp( s, term, static_cast<int>( len ) ) )
					return true;
			}
		}
		term = end ? end + 1 : nullptr;
	}
	return false;
}
} // namespace

struct CMaterial::State
{
	// Immutable while visible to an in-flight frame. Only refcounts and replay params change on the owner.
	const char *name = "";
	CUtlString group;
	MaterialHandle_t handle = kInvalidMaterial;
	int enumerationID = -1;
	CInterlockedInt references{ 0 };
	bool fileEntry = false, isError = false, failed = false;
	bool varsReady = false, ready = false, loading = false, initializing = false;
	bool fromWhitelist = false, deletePending = false;
	const char *loadFailure = nullptr;
	int findContext = MATERIAL_FINDCONTEXT_NONE;
	KeyValues *definition = nullptr, *proxyKeys = nullptr;
	VmtFiles files;
	CMaterialProxies proxies;
	CUtlVector<IMaterialVar *> producer, replay;
	int studioMaterialSlots[StudioMaterialVarCount];

	// Passes belong to the render owner. Producer queries only read the metadata published under a drain.
	struct SnapshotInfo
	{
		VertexFormat_t vertexFormat = 0;
		MorphFormat_t morphFormat = 0;
		int numPasses = 0;
		bool translucent = false, alphaTested = false;
	};

	SnapshotInfo producerInfo;
	IShader *shader = nullptr;
	bool replayFailed = false;
	MaterialPasses passes;
	int flags = -1, flags2 = -1, flagsDefined = -1, flagsDefined2 = -1, alpha = -1, color = -1;
	IMaterial *page = nullptr;
	float offset[2]{};
	float scale[2]{ 1.0f, 1.0f };
	int width = kDefaultMappingSize, height = kDefaultMappingSize;
	ITexture *representative = nullptr;
	Vector reflectivity{ 0.2f, 0.2f, 0.2f };

	~State()
	{
		Uncache();
		DeleteKeys( definition );
	}

	const CUtlVector<IMaterialVar *> &Selected() const { return CMaterialVarBank::InReplay() ? replay : producer; }

	CUtlVector<IMaterialVar *> &Selected() { return CMaterialVarBank::InReplay() ? replay : producer; }

	void ClearSnapshots()
	{
		for ( MaterialSnapshotSet &variant : passes.variants )
			variant.contexts.PurgeAndDeleteElements();
		passes.variants.Purge();
		passes.vertexFormat = passes.vertexUsage = 0;
		passes.morphFormat = 0;
		passes.translucent = passes.alphaTested = false;
		++passes.varChangeID;
	}

	SnapshotInfo ReplayInfo() const
	{
		return { passes.vertexFormat, passes.morphFormat,
		         passes.variants.IsEmpty() ? 0 : passes.variants[0].snapshots.Count(), passes.translucent,
		         passes.alphaTested };
	}

	SnapshotInfo Info() const { return CMaterialVarBank::InReplay() ? ReplayInfo() : producerInfo; }

	void BuildSnapshots( IMaterial &material )
	{
		ClearSnapshots();
		replayFailed = false;
		passes.shader = shader;
		replayFailed = !BuildMaterialSnapshots( material, *shader );
		if ( !CMaterialVarBank::InReplay() )
		{
			producerInfo = ReplayInfo();
			ready = !replayFailed;
			failed = replayFailed;
		}
	}

	void Uncache()
	{
		proxies.Clear();
		DeleteKeys( proxyKeys );
		ClearSnapshots();
		ReleaseTexture( representative );
		representative = nullptr;
		ReleaseMaterial( page );
		page = nullptr;
		if ( references > 0 && !producer.IsEmpty() )
			++s_MaterialVarGeneration;
		ClearVars( producer );
		ClearVars( replay );
		passes.shader = nullptr;
		shader = nullptr;
		producerInfo = {};
		replayFailed = false;
		flags = flags2 = flagsDefined = flagsDefined2 = alpha = color = -1;
		width = height = kDefaultMappingSize;
		reflectivity.Init( 0.2f, 0.2f, 0.2f );
		varsReady = ready = failed = false;
		loadFailure = nullptr;
		if ( fileEntry && !definition && !files.IsEmpty() )
		{
			char path[kMaterialNameLength + 16];
			const char *pathId = FormatMaterialAssetPath( name, "vmt", path, sizeof( path ) );
			g_pFullFileSystem->NotifyFileUnloaded( path, pathId );
		}
		files.RemoveAll();
	}

	void PairVars( IMaterial &material )
	{
		for ( int i = 0; i < producer.Count(); ++i )
		{
			if ( i == replay.Count() )
				replay.AddToTail( new CMaterialVar( &material, producer[i]->GetName() ) );
			replay[i]->CopyFrom( producer[i] );
			CMaterialVarBank::Pair( AsVar( producer[i] ), AsVar( replay[i] ), i, passes.varChangeID );
		}
	}

	void UnpairVars()
	{
		for ( IMaterialVar *var : producer )
			CMaterialVarBank::Unpair( AsVar( var ) );
		for ( IMaterialVar *var : replay )
			CMaterialVarBank::Unpair( AsVar( var ) );
	}

	uint32 Flags( int index ) const
	{
		IMaterialVar *var = Param( Selected(), index );
		return var ? static_cast<uint32>( var->GetIntValueFast() ) : 0;
	}
};

class CMaterialRegistry
{
public:
	using Entry = CMaterial::State;

	static Entry &Get( IMaterial &material ) { return *static_cast<CMaterial &>( material ).m_State; }

	static const Entry &Get( const IMaterial &material ) { return *static_cast<const CMaterial &>( material ).m_State; }

	static bool EnsureVars( IMaterial &material );
	static bool Precache( IMaterial &material );

	CMaterial *Add( const char *name, const char *group, bool manual, KeyValues *keys, int findContext );
	CMaterial *Find( const char *name, bool manual ) const;
	void Delete( IMaterial &material );
	void Stop();

	void BeginWalk() { ++m_WalkDepth; }

	void EndWalk();

	MaterialHandle_t First() const { return m_Dict.FirstInorder(); }

	MaterialHandle_t Next( MaterialHandle_t h ) const { return m_Dict.NextInorder( h ); }

	CMaterial *At( MaterialHandle_t h ) const { return m_Dict.IsValidIndex( h ) ? m_Dict[h].material : nullptr; }

	int Count() const { return static_cast<int>( m_Dict.Count() ); }

	CMaterial *m_Error = nullptr;
	CMaterialVar *m_Dummy[2]{};
	CUtlDict<uint8> m_Warnings;

private:
	struct Node
	{
		CUtlSymbol name;
		bool manual;
		CMaterial *material;
	};

	static bool Less( const Node &a, const Node &b ) { return a.manual == b.manual ? a.name < b.name : a.manual; }

	CUtlSymbolTable m_Names;
	CUtlRBTree<Node, MaterialHandle_t> m_Dict{ 0, 0, Less };
	CUtlVector<IMaterial *> m_PendingDelete;
	int m_WalkDepth = 0;
	bool m_Stopping = false;
};

namespace
{
CMaterialRegistry s_Materials;

class CMaterialWalk
{
public:
	CMaterialWalk() { s_Materials.BeginWalk(); }

	~CMaterialWalk() { s_Materials.EndWalk(); }
};

void SetFlagVar( IMaterialVar *var, uint32 value )
{
	if ( var )
		var->SetIntValue( static_cast<int>( value ) );
}

} // namespace

void SetMaterialShaderDefault( IShader &shader, int index, IMaterialVar &var )
{
	if ( var.IsDefined() )
		return;
	const auto type = shader.GetParamType( index );
	// Unauthored textures must remain undefined so optional texture branches don't load editor defaults.
	if ( type == SHADER_PARAM_TYPE_TEXTURE || type == SHADER_PARAM_TYPE_ENVMAP )
		return;
	const char *value = shader.GetParamDefault( index );
	if ( value && *value )
	{
		SetVmtVar( var, value, type );
		return;
	}
	switch ( type )
	{
	case SHADER_PARAM_TYPE_MATERIAL:
		var.SetMaterialValue( nullptr );
		break;
	case SHADER_PARAM_TYPE_STRING:
		break;
	case SHADER_PARAM_TYPE_COLOR:
		var.SetVecValue( 1.0f, 1.0f, 1.0f );
		break;
	default:
		SetVmtVar( var, "", type );
		break;
	}
}

namespace
{
void ParseParams( IMaterial &material, IShader *shader, KeyValues &root, KeyValues *overrides, const VmtCaps &caps,
                  uint32 modelDefault )
{
	auto &state = CMaterialRegistry::Get( material );
	auto &vars = state.producer;
	ClearVars( vars );
	const int declared = shader ? shader->GetNumParams() : 0;
	vars.EnsureCapacity( declared );
	for ( int i = 0; i < declared; ++i )
		vars.AddToTail( new CMaterialVar( &material, shader->GetParamName( i ) ) );

	state.flags = ParamIndex( vars, "$flags" );
	state.flags2 = ParamIndex( vars, "$flags2" );
	state.alpha = ParamIndex( vars, "$alpha" );
	state.color = ParamIndex( vars, "$color" );
	const int flagsDefined = state.flagsDefined = ParamIndex( vars, "$flags_defined" );
	const int flagsDefined2 = state.flagsDefined2 = ParamIndex( vars, "$flags_defined2" );
	uint32 flags = modelDefault, defined = modelDefault, flags2 = 0, defined2 = 0;
	CUtlVector<uint8> priorities;
	priorities.SetCount( declared );
	if ( declared )
		memset( priorities.Base(), 0, declared * sizeof( uint8 ) );

	KeyValues *const layers[] = { &root, overrides };
	for ( int layer = 0; layer < ARRAYSIZE( layers ); ++layer )
	{
		KeyValues *keys = layers[layer];
		if ( !keys )
			continue;

		uint32 namedMask = 0, namedValues = 0;
		for ( KeyValues *kv = keys->GetFirstValue(); kv; kv = kv->GetNextValue() )
		{
			const char *name = VmtParameterName( kv->GetName(), caps );
			if ( !name )
				continue;
			char trimmed[kMaterialNameLength];
			const int len = MIN( V_strlen( name ), kMaterialNameLength - 1 );
			V_strncpy( trimmed, name, len + 1 );
			int last = len;
			while ( last > 0 && strchr( " \t\r\n", trimmed[last - 1] ) )
				trimmed[--last] = '\0';
			name = trimmed;
			if ( !*name || !V_stricmp( name, "$fallbackmaterial" ) )
				continue;

			if ( shader )
			{
				const uint32 bit = VmtMaterialFlag( name );
				if ( bit )
				{
					if ( !( namedMask & bit ) )
					{
						namedMask |= bit;
						if ( kv->GetInt() )
							namedValues |= bit;
					}
					continue;
				}
			}

			int index = ParamIndex( vars, name );
			if ( index < 0 )
			{
				index = vars.AddToTail( new CMaterialVar( &material, name ) );
				priorities.AddToTail( 0 );
			}
			const bool conditional = strchr( kv->GetName(), '?' ) != nullptr;
			const auto priority = static_cast<uint8>( 1 + 2 * layer + conditional );
			if ( priorities[index] > priority || ( priorities[index] == priority && !conditional ) )
				continue;
			priorities[index] = priority;

			const char *text = kv->GetString();
			if ( state.flags >= 0 && index == state.flags )
			{
				flags = static_cast<uint32>( strtoul( text, nullptr, 0 ) );
				defined = UINT32_MAX;
			}
			else if ( state.flags2 >= 0 && index == state.flags2 )
			{
				flags2 = static_cast<uint32>( strtoul( text, nullptr, 0 ) );
				defined2 = UINT32_MAX;
			}
			else if ( flagsDefined >= 0 && index == flagsDefined )
				defined = static_cast<uint32>( strtoul( text, nullptr, 0 ) );
			else if ( flagsDefined2 >= 0 && index == flagsDefined2 )
				defined2 = static_cast<uint32>( strtoul( text, nullptr, 0 ) );
			else if ( *text )
				SetVmtVar( *vars[index], text, index < declared ? shader->GetParamType( index ) : -1 );
		}
		flags = ( flags & ~namedMask ) | namedValues;
		defined |= namedMask;
	}

	if ( state.findContext == MATERIAL_FINDCONTEXT_ISONAMODEL )
	{
		flags &= ~static_cast<uint32>( MATERIAL_VAR_IGNOREZ );
		defined |= MATERIAL_VAR_IGNOREZ;
	}
	SetFlagVar( Param( vars, state.flags ), flags );
	SetFlagVar( Param( vars, flagsDefined ), defined );
	SetFlagVar( Param( vars, state.flags2 ), flags2 );
	SetFlagVar( Param( vars, flagsDefined2 ), defined2 );

	if ( shader )
	{
		InitMaterialShaderParams( *shader, vars.Base(), state.name );
		for ( int i = 0; i < declared; ++i )
			SetMaterialShaderDefault( *shader, i, *vars[i] );
	}
}

bool LoadSubrect( IMaterial &material, KeyValues &keys, const VmtCaps &caps )
{
	auto &state = CMaterialRegistry::Get( material );
	float x, y, width, height;
	if ( sscanf( keys.GetString( "$pos" ), "%f %f", &x, &y ) != 2 ||
	     sscanf( keys.GetString( "$size" ), "%f %f", &width, &height ) != 2 || !std::isfinite( x ) ||
	     !std::isfinite( y ) || !std::isfinite( width ) || !std::isfinite( height ) || width < 2.0f || height < 2.0f ||
	     width >= static_cast<float>( INT_MAX ) || height >= static_cast<float>( INT_MAX ) )
		return false;

	IMaterial *page = MaterialSystem().FindMaterial( keys.GetString( "$material" ), TEXTURE_GROUP_DECAL, false );
	if ( page == &material || CMaterialRegistry::Get( *page ).loading || page->IsErrorMaterial() )
		return false;
	const int pageWidth = page->GetMappingWidth(), pageHeight = page->GetMappingHeight();
	if ( pageWidth <= 0 || pageHeight <= 0 )
		return false;

	state.page = page;
	RetainMaterial( page );
	state.width = static_cast<int>( width );
	state.height = static_cast<int>( height );
	state.offset[0] = ( x + 1.0f ) / static_cast<float>( pageWidth );
	state.offset[1] = ( y + 1.0f ) / static_cast<float>( pageHeight );
	state.scale[0] = ( width - 2.0f ) / static_cast<float>( pageWidth );
	state.scale[1] = ( height - 2.0f ) / static_cast<float>( pageHeight );
	ParseParams( material, nullptr, keys, nullptr, caps, 0 );
	return true;
}

const char *LoadShaderVars( IMaterial &material, KeyValues *keys, const VmtCaps &caps )
{
	auto &state = CMaterialRegistry::Get( material );
	CUtlVectorFixedGrowable<IShader *, 8> visitedShaders;
	CUtlVectorFixedGrowable<CUtlString, 4> visitedMaterials;
	visitedMaterials.AddToTail( CUtlString( state.name ) );
	CUtlString shaderName( keys->GetName() );
	KeyValues *overrides = nullptr;
	bool selectedBuiltin = false;
	uint32 model = 0;

	// Consume the resolved VMT (replaced in-place when a shader requests a material fallback).
	for ( int attempt = 0; attempt < kMaxFallbacks; ++attempt )
	{
		if ( !V_stricmp( shaderName, "subrect" ) )
		{
			const bool ok = LoadSubrect( material, *keys, caps );
			keys->deleteThis();
			return ok ? nullptr : "could not resolve subrect";
		}
		IShader *shader = FindShader( shaderName );
		if ( !overrides && !selectedBuiltin )
		{
			overrides = VmtFallbackBlock( *keys, shaderName, caps );
			selectedBuiltin = overrides != nullptr;
		}
		if ( shader && !visitedShaders.HasElement( shader ) )
		{
			visitedShaders.AddToTail( shader );
			ParseParams( material, shader, *keys, overrides, caps, model );
			const char *fallback = shader->GetFallbackShader( state.producer.Base() );
			if ( !fallback || !*fallback )
			{
				state.shader = shader;
				KeyValues *proxies = overrides ? FindVmtBlock( *overrides, "Proxies" ) : nullptr;
				if ( !proxies )
					proxies = FindVmtBlock( *keys, "Proxies" );
				state.proxyKeys = proxies ? proxies->MakeCopy() : nullptr;
				keys->deleteThis();
				return nullptr;
			}
			shaderName = fallback;
			model = state.Flags( state.flags ) & MATERIAL_VAR_MODEL;
			if ( !selectedBuiltin )
				overrides = FindVmtBlock( *keys, shaderName );
		}
		else if ( shader )
			break;

		const char *fallbackMaterial = overrides ? overrides->GetString( "$fallbackmaterial", nullptr ) : nullptr;
		if ( !fallbackMaterial )
			fallbackMaterial = keys->GetString( "$fallbackmaterial" );
		if ( *fallbackMaterial )
		{
			char name[kMaterialNameLength];
			if ( !NormalizeMaterialName( fallbackMaterial, name ) || visitedMaterials.HasElement( CUtlString( name ) ) )
				break;
			visitedMaterials.AddToTail( CUtlString( name ) );
			DeleteKeys( keys );
			keys = LoadVmt( *g_pFullFileSystem, name, state.files );
			if ( !keys )
				break;
			shaderName = keys->GetName();
			visitedShaders.RemoveAll();
			overrides = nullptr;
			selectedBuiltin = false;
		}
		else if ( !shader )
			break;
	}

	DeleteKeys( keys );
	return "could not resolve shader fallback";
}

ITexture *RepresentativeTexture( CMaterialRegistry::Entry &state )
{
	const char *const choices[] = { "$basetexture", "$envmapmask", "$bumpmap", "$dudvmap", "$normalmap" };
	for ( const char *name : choices )
	{
		IMaterialVar *var = Param( state.producer, ParamIndex( state.producer, name ) );
		if ( var && var->IsTexture() )
			return var->GetTextureValue();
	}
	return &ErrorTexture();
}

IMaterial &ResolvedMaterial( IMaterial &material )
{
	CMaterialRegistry::EnsureVars( material );
	return *BackingMaterial( &material );
}

IMaterial &ReplayBackingMaterial( IMaterial &material )
{
	IMaterial &backing = *BackingMaterial( &material );
	return CMaterialRegistry::Get( backing ).replayFailed ? ErrorMaterial() : backing;
}

CMaterialRegistry::Entry &CachedEntry( IMaterial &material )
{
	CMaterialRegistry::Precache( material );
	IMaterial &backing =
	    CMaterialVarBank::InReplay() ? ReplayBackingMaterial( material ) : *BackingMaterial( &material );
	return CMaterialRegistry::Get( backing );
}
} // namespace

CMaterial *CMaterialRegistry::Add( const char *name, const char *group, bool manual, KeyValues *keys, int findContext )
{
	const CUtlSymbol symbol = m_Names.AddString( name );
	if ( !symbol.IsValid() || Count() >= kInvalidMaterial )
	{
		DeleteKeys( keys );
		WarnMaterialOnce( name, "material dictionary is full" );
		return nullptr;
	}
	auto *material = new CMaterial;
	auto &state = Get( *material );
	state.name = m_Names.String( symbol );
	state.group = group ? group : TEXTURE_GROUP_OTHER;
	state.fileEntry = !manual;
	state.definition = keys;
	state.findContext = findContext;
	state.handle = m_Dict.Insert( { symbol, manual, material } );
	state.enumerationID = state.handle;
	return material;
}

CMaterial *CMaterialRegistry::Find( const char *name, bool manual ) const
{
	Assert( ThreadInMainThread() );
	const CUtlSymbol symbol = m_Names.Find( name );
	return symbol.IsValid() ? At( m_Dict.FindFirst( { symbol, manual, nullptr } ) ) : nullptr;
}

bool CMaterialRegistry::EnsureVars( IMaterial &material )
{
	auto &state = Get( material );
	if ( state.varsReady )
		return !state.failed;
	if ( state.loading )
		return false;

	Assert( ThreadInMainThread() );
	CMaterialEdit edit;
	state.loading = true;
	KeyValues *keys = LoadVmt( *g_pFullFileSystem, state.name, state.files, state.definition );
	if ( !keys )
		state.loadFailure = "could not resolve VMT or include";
	else
	{
		state.loadFailure = LoadShaderVars( material, keys, CurrentVmtCaps() );
		if ( state.loadFailure )
			ClearVars( state.producer );
	}
	state.failed = state.loadFailure != nullptr;

	state.varsReady = true;
	state.loading = false;
	if ( !state.failed )
	{
		state.PairVars( material );
		// Both banks keep the parsed slot order; a material transaction rebuilds it on reparse.
		if ( !state.page )
			for ( int slot = 0; slot < StudioMaterialVarCount; ++slot )
				state.studioMaterialSlots[slot] = ParamIndex( state.producer, StudioMaterialVarName( slot ) );
		state.proxies.Load( material, state.proxyKeys );
	}
	return !state.failed;
}

bool CMaterialRegistry::Precache( IMaterial &material )
{
	auto &state = Get( material );
	if ( state.ready || state.initializing )
		return true;
	if ( !EnsureVars( material ) )
	{
		if ( state.loadFailure )
			WarnMaterialOnce( state.name, state.loadFailure );
		if ( !state.isError && !state.loading )
			Precache( ErrorMaterial() );
		return false;
	}
	if ( state.ready || state.initializing )
		return true;
	if ( state.page )
		return Precache( *state.page );

	Assert( ThreadInMainThread() );
	CMaterialEdit edit;
	state.initializing = true;
	state.UnpairVars();
	IShader &shader = *state.shader;
	const int declared = shader.GetNumParams();
	for ( int i = 0; i < declared; ++i )
	{
		IMaterialVar *var = state.producer[i];
		if ( shader.GetParamType( i ) == SHADER_PARAM_TYPE_MATERIAL && var->GetType() == MATERIAL_VAR_TYPE_STRING )
			var->SetMaterialValue( MaterialSystem().FindMaterial( var->GetStringValue(), state.group, false ) );
	}
	InitMaterialShaderInstance( shader, state.producer.Base(), state.name, state.group );
	state.PairVars( material );
	ReleaseTexture( state.representative );
	state.representative = RepresentativeTexture( state );
	RetainTexture( state.representative );
	state.width = state.representative->GetMappingWidth();
	state.height = state.representative->GetMappingHeight();
	IMaterialVar *baseTexture = Param( state.producer, ParamIndex( state.producer, "$basetexture" ) );
	if ( baseTexture && baseTexture->IsTexture() )
		TextureReflectivity( *baseTexture->GetTextureValue(), state.reflectivity );
	state.BuildSnapshots( material );
	state.initializing = false;
	if ( !state.ready )
	{
		WarnMaterialOnce( state.name, "shader produced no valid render state", shader.GetName() );
		if ( !state.isError )
			Precache( ErrorMaterial() );
	}
	return state.ready;
}

void CMaterialRegistry::Delete( IMaterial &material )
{
	auto &state = Get( material );
	if ( m_Stopping || state.isError || state.loading || state.initializing || state.handle == kInvalidMaterial )
		return;
	if ( m_WalkDepth )
	{
		if ( !state.deletePending )
		{
			state.deletePending = true;
			m_PendingDelete.AddToTail( &material );
		}
		return;
	}
	CMaterialEdit edit;
	// Queued references drained before this test may have been the last owners.
	if ( state.references > 0 )
		return;
	edit.FlushBufferedPrimitives();
	m_Dict.RemoveAt( state.handle );
	state.handle = kInvalidMaterial;
	delete static_cast<CMaterial *>( &material );
}

void CMaterialRegistry::EndWalk()
{
	if ( --m_WalkDepth )
		return;
	// Batch processing also protects pointers to objects whose proxy destructors request more deletions.
	++m_WalkDepth;
	while ( !m_PendingDelete.IsEmpty() )
	{
		IMaterial *material = m_PendingDelete.Tail();
		m_PendingDelete.RemoveMultipleFromTail( 1 );
		auto &state = Get( *material );
		if ( state.references <= 0 )
		{
			m_Dict.RemoveAt( state.handle );
			delete static_cast<CMaterial *>( material );
		}
		else
			state.deletePending = false;
	}
	--m_WalkDepth;
}

void CMaterialRegistry::Stop()
{
	m_Stopping = true;
	// Cut all inter-material and texture references before destroying any identities.
	for ( auto h = First(); h != kInvalidMaterial; h = Next( h ) )
		Get( *At( h ) ).Uncache();
	for ( auto h = First(); h != kInvalidMaterial; h = Next( h ) )
		delete At( h );
	m_Dict.Purge();
	m_Error = nullptr;
	for ( CMaterialVar *&var : m_Dummy )
	{
		delete var;
		var = nullptr;
	}
	m_Names.RemoveAll();
	m_Warnings.Purge();
	ClearMaterialVarSymbols();
	m_Stopping = false;
}

void WarnMaterialOnce( const char *name, const char *reason, const char *detail )
{
	char key[2 * kMaterialNameLength];
	V_snprintf( key, sizeof( key ), "%s|%s|%s", name, reason, detail );
	if ( !s_Materials.m_Warnings.IsValidIndex( s_Materials.m_Warnings.Find( key ) ) )
	{
		s_Materials.m_Warnings.Insert( key, 0 );
		Warning( "Material '%s': %s%s%s\n", name, reason, *detail ? ": " : "", detail );
	}
}

bool InitMaterials()
{
	s_Materials.m_Dummy[0] = new CMaterialVar( nullptr, "$dummy" );
	s_Materials.m_Dummy[1] = new CMaterialVar( nullptr, "$dummy" );
	KeyValues *keys = new KeyValues( "UnlitGeneric" );
	keys->SetString( "$basetexture", "error" );
	keys->SetInt( "$model", 1 );
	keys->SetFloat( "$decalscale", 0.05f );
	auto *error = s_Materials.Add( "___error", TEXTURE_GROUP_OTHER, true, keys, MATERIAL_FINDCONTEXT_NONE );
	s_Materials.m_Error = error;
	auto &state = CMaterialRegistry::Get( *error );
	state.isError = true;
	error->IncrementReferenceCount();
	if ( CMaterialRegistry::Precache( *error ) )
		return true;
	s_Materials.Stop();
	return false;
}

void ShutdownMaterials()
{
	CMaterialEdit edit;
	edit.FlushBufferedPrimitives();
	s_Materials.Stop();
}

IMaterial &ErrorMaterial()
{
	return *s_Materials.m_Error;
}

namespace
{
class CStudioMaterialVars final : public IStudioMaterialVarsDX12
{
public:
	CStudioMaterialVarViewDX12 Get( IMaterial &material ) const override
	{
		const auto &state = CMaterialRegistry::Get( material );
		if ( ( !state.varsReady && !CMaterialRegistry::EnsureVars( material ) ) || state.failed || state.page )
			return {};
		return { state.Selected().Base(), state.studioMaterialSlots };
	}
};
CStudioMaterialVars s_StudioMaterialVars;
} // namespace

IStudioMaterialVarsDX12 &StudioMaterialVars()
{
	return s_StudioMaterialVars;
}

IMaterial *BackingMaterial( IMaterial *material )
{
	while ( material )
	{
		const auto &state = CMaterialRegistry::Get( *material );
		if ( state.failed && !state.isError )
			return s_Materials.m_Error;
		if ( !state.page )
			break;
		material = state.page;
	}
	return material;
}

IMaterial *BindMaterial( IMaterial *material, void *proxyData )
{
	if ( !material )
		material = &ErrorMaterial();
	CMaterialRegistry::Precache( *material );
	if ( material->IsErrorMaterial() )
		return &ErrorMaterial();
	if ( !CMaterialVarBank::InReplay() )
	{
		auto &proxies = CMaterialRegistry::Get( *BackingMaterial( material ) ).proxies;
		if ( !proxies.IsEmpty() )
		{
			IMaterial *replacement = proxies.Replacement( *material );
			if ( replacement != material )
			{
				material = replacement;
				if ( !CMaterialRegistry::Precache( *material ) )
					return &ErrorMaterial();
				CMaterialRegistry::Get( *BackingMaterial( material ) ).proxies.Bind( proxyData );
			}
			else
				proxies.Bind( proxyData );
		}
	}
	return material;
}

void RetainMaterial( IMaterial *material )
{
	if ( material )
		material->IncrementReferenceCount();
}

void ReleaseMaterial( IMaterial *material )
{
	if ( material )
		material->DecrementReferenceCount();
}

bool MaterialHasReferences( IMaterial &material )
{
	return CMaterialRegistry::Get( material ).references > 0;
}

void EnsureMaterialTextures( IMaterial *material )
{
	if ( material )
		CMaterialRegistry::Precache( *material );
}

IMaterialVar **ReplayLocalMaterialParams( IMaterial &material )
{
	return CMaterialRegistry::Get( material ).replay.Base();
}

MaterialPasses &ReplayMaterialPasses( IMaterial &material )
{
	return CMaterialRegistry::Get( ReplayBackingMaterial( material ) ).passes;
}

MaterialPasses &ReplayMaterialPasses( IMaterial &material, IMaterialVar **&params )
{
	auto &state = CMaterialRegistry::Get( ReplayBackingMaterial( material ) );
	params = state.replay.Base();
	return state.passes;
}

void AssignMaterialEnumerationIDs()
{
	int id = 0;
	for ( auto h = s_Materials.First(); h != kInvalidMaterial; h = s_Materials.Next( h ) )
		CMaterialRegistry::Get( *s_Materials.At( h ) ).enumerationID = id++;
}

void RecomputeMaterialSnapshots()
{
	CMaterialEdit edit;
	CMaterialWalk walk;
	g_pShaderAPI->FlushBufferedPrimitives();
	g_pShaderAPI->ClearSnapshots();
	for ( auto h = s_Materials.First(); h != kInvalidMaterial; h = s_Materials.Next( h ) )
	{
		if ( IMaterial *material = s_Materials.At( h ); CMaterialRegistry::Get( *material ).ready )
			material->RecomputeStateSnapshots();
	}
	g_pShaderAPI->ResetRenderState();
}

void ReloadMaterialFiles( IFileList &files )
{
	CMaterialEdit edit;
	CMaterialWalk walk;
	CUtlVector<IMaterial *> reload;
	for ( auto h = s_Materials.First(); h != kInvalidMaterial; h = s_Materials.Next( h ) )
	{
		IMaterial *material = s_Materials.At( h );
		auto &state = CMaterialRegistry::Get( *material );
		state.fromWhitelist = false;
		if ( !state.fileEntry || state.definition )
			continue;
		char path[kMaterialNameLength + 16];
		for ( FileNameHandle_t file : state.files )
		{
			if ( g_pFullFileSystem->String( file, path, sizeof( path ) ) && files.IsFileInList( path ) )
			{
				reload.AddToTail( material );
				break;
			}
		}
	}
	for ( IMaterial *material : reload )
	{
		material->Refresh();
		CMaterialRegistry::Get( *material ).fromWhitelist = true;
	}
}

CMaterial::CMaterial() : m_State( new State ) {}

CMaterial::~CMaterial()
{
	delete m_State;
}

const char *CMaterial::GetName() const
{
	return m_State->name;
}

const char *CMaterial::GetTextureGroupName() const
{
	return m_State->group;
}

void CMaterial::IncrementReferenceCount()
{
	++m_State->references;
}

void CMaterial::DecrementReferenceCount()
{
	--m_State->references;
}

int CMaterial::GetEnumerationID() const
{
	return m_State->enumerationID;
}

int CMaterial::GetMappingWidth()
{
	CMaterialRegistry::Precache( *this );
	return m_State->page ? m_State->width : CMaterialRegistry::Get( *BackingMaterial( this ) ).width;
}

int CMaterial::GetMappingHeight()
{
	CMaterialRegistry::Precache( *this );
	return m_State->page ? m_State->height : CMaterialRegistry::Get( *BackingMaterial( this ) ).height;
}

int CMaterial::GetNumAnimationFrames()
{
	ITexture *texture = CachedEntry( *this ).representative;
	return texture ? texture->GetNumAnimationFrames() : 1;
}

bool CMaterial::InMaterialPage()
{
	CMaterialRegistry::EnsureVars( *this );
	return m_State->page != nullptr;
}

void CMaterial::GetMaterialOffset( float *offset )
{
	CMaterialRegistry::EnsureVars( *this );
	offset[0] = m_State->page ? m_State->offset[0] : 0.0f;
	offset[1] = m_State->page ? m_State->offset[1] : 0.0f;
}

void CMaterial::GetMaterialScale( float *scale )
{
	CMaterialRegistry::EnsureVars( *this );
	scale[0] = m_State->page ? m_State->scale[0] : 1.0f;
	scale[1] = m_State->page ? m_State->scale[1] : 1.0f;
}

IMaterial *CMaterial::GetMaterialPage()
{
	CMaterialRegistry::EnsureVars( *this );
	return m_State->page;
}

IMaterialVar *CMaterial::FindVar( const char *name, bool *found, bool complain )
{
	unsigned token = 0;
	IMaterialVar *var = FindVarFast( name, &token );
	if ( found )
		*found = var != nullptr;
	if ( var )
		return var;
	if ( complain && !CMaterialVarBank::InReplay() )
		WarnMaterialOnce( GetName(), "unknown material variable", name );
	return s_Materials.m_Dummy[CMaterialVarBank::InReplay()];
}

IMaterialVar *CMaterial::FindVarFast( const char *name, unsigned int *token )
{
	CMaterialRegistry::EnsureVars( *this );
	if ( m_State->page )
	{
		if ( IMaterialVar *var = m_State->page->FindVarFast( name, token ) )
			return var;
	}
	else if ( m_State->failed && !m_State->isError )
		return ErrorMaterial().FindVarFast( name, token );

	const auto &vars = m_State->Selected();
	const unsigned cached = ( *token >> 16 ) - 1;
	if ( cached < static_cast<unsigned>( vars.Count() ) )
	{
		IMaterialVar *var = vars[static_cast<int>( cached )];
		if ( static_cast<uint16>( *token ) == var->GetNameAsSymbol() && !V_stricmp( var->GetName(), name ) )
			return var;
	}
	const int index = ParamIndex( vars, name );
	if ( index < 0 )
	{
		*token = 0;
		return nullptr;
	}
	IMaterialVar *var = vars[index];
	*token = ( static_cast<unsigned>( index + 1 ) << 16 ) | var->GetNameAsSymbol();
	return var;
}

void CMaterial::RecomputeStateSnapshots()
{
	if ( m_State->page )
	{
		m_State->page->RecomputeStateSnapshots();
		return;
	}
	if ( !m_State->ready )
		return;
	if ( CMaterialVarBank::InReplay() )
	{
		g_pShaderAPI->FlushBufferedPrimitives();
		m_State->BuildSnapshots( *this );
		return;
	}
	CMaterialEdit edit;
	g_pShaderAPI->FlushBufferedPrimitives();
	m_State->BuildSnapshots( *this );
}

bool CMaterial::IsTranslucent()
{
	auto &state = CachedEntry( *this );
	auto *shader = state.shader;
	if ( !shader )
		return false;
	const uint32 flags = state.Flags( state.flags );
	const IMaterialVar *alpha = Param( state.Selected(), state.alpha );
	const bool modulated = alpha && alpha->GetFloatValueFast() < 1.0f &&
	    !( flags & ( MATERIAL_VAR_NOALPHAMOD | MATERIAL_VAR_IGNORE_ALPHA_MODULATION ) );
	return state.Info().translucent || modulated || shader->IsTranslucent( state.Selected().Base() );
}

bool CMaterial::IsAlphaTested()
{
	const auto &state = CachedEntry( *this );
	return state.Info().alphaTested || ( state.Flags( state.flags ) & MATERIAL_VAR_ALPHATEST ) != 0;
}

bool CMaterial::IsVertexLit()
{
	const auto &state = CMaterialRegistry::Get( ResolvedMaterial( *this ) );
	return ( state.Flags( state.flags2 ) & MATERIAL_VAR2_LIGHTING_VERTEX_LIT ) != 0;
}

VertexFormat_t CMaterial::GetVertexFormat() const
{
	return CachedEntry( const_cast<CMaterial &>( *this ) ).Info().vertexFormat;
}

MorphFormat_t CMaterial::GetMorphFormat() const
{
	return CachedEntry( const_cast<CMaterial &>( *this ) ).Info().morphFormat;
}

bool CMaterial::HasProxy() const
{
	auto &material = ResolvedMaterial( const_cast<CMaterial &>( *this ) );
	return !CMaterialRegistry::Get( material ).proxies.IsEmpty();
}

bool CMaterial::UsesEnvCubemap()
{
	const auto &state = CMaterialRegistry::Get( ResolvedMaterial( *this ) );
	return ( state.Flags( state.flags2 ) & MATERIAL_VAR2_USES_ENV_CUBEMAP ) != 0;
}

bool CMaterial::NeedsTangentSpace()
{
	const auto &state = CMaterialRegistry::Get( ResolvedMaterial( *this ) );
	return ( state.Flags( state.flags2 ) & MATERIAL_VAR2_NEEDS_TANGENT_SPACES ) != 0;
}

bool CMaterial::NeedsPowerOfTwoFrameBufferTexture( bool specificToFrame )
{
	auto &state = CachedEntry( *this );
	return state.shader && state.shader->NeedsPowerOfTwoFrameBufferTexture( state.Selected().Base(), specificToFrame );
}

bool CMaterial::NeedsFullFrameBufferTexture( bool specificToFrame )
{
	auto &state = CachedEntry( *this );
	return state.shader && state.shader->NeedsFullFrameBufferTexture( state.Selected().Base(), specificToFrame );
}

bool CMaterial::NeedsSoftwareSkinning()
{
	return GetMaterialVarFlag( MATERIAL_VAR_NEEDS_SOFTWARE_SKINNING );
}

void CMaterial::AlphaModulate( float value )
{
	auto &state = CMaterialRegistry::Get( ResolvedMaterial( *this ) );
	if ( IMaterialVar *var = Param( state.Selected(), state.alpha ) )
		var->SetFloatValue( value );
}

void CMaterial::ColorModulate( float r, float g, float b )
{
	auto &state = CMaterialRegistry::Get( ResolvedMaterial( *this ) );
	if ( IMaterialVar *var = Param( state.Selected(), state.color ) )
		var->SetVecValue( r, g, b );
}

void CMaterial::SetMaterialVarFlag( MaterialVarFlags_t flag, bool on )
{
	IMaterial &material = ResolvedMaterial( *this );
	auto &state = CMaterialRegistry::Get( material );
	const uint32 value = state.Flags( state.flags );
	const uint32 bit = static_cast<uint32>( flag );
	const uint32 updated = on ? value | bit : value & ~bit;
	if ( updated == value )
		return;
	constexpr uint32 kDynamicFlags = MATERIAL_VAR_DEBUG | MATERIAL_VAR_NO_DRAW | MATERIAL_VAR_IGNORE_ALPHA_MODULATION;
	const bool rebuild = state.ready && ( bit & ~kDynamicFlags ) != 0;
	const bool transact = rebuild && !CMaterialVarBank::InReplay();
	if ( transact )
		BeginMaterialTransaction();
	if ( rebuild )
		g_pShaderAPI->FlushBufferedPrimitives();
	SetFlagVar( Param( state.Selected(), state.flags ), updated );
	SetFlagVar( Param( state.Selected(), state.flagsDefined ), state.Flags( state.flagsDefined ) | bit );
	if ( rebuild )
		state.BuildSnapshots( material );
	if ( transact )
		EndMaterialTransaction();
}

bool CMaterial::GetMaterialVarFlag( MaterialVarFlags_t flag ) const
{
	const auto &state = CMaterialRegistry::Get( ResolvedMaterial( const_cast<CMaterial &>( *this ) ) );
	return ( state.Flags( state.flags ) & static_cast<uint32>( flag ) ) != 0;
}

void CMaterial::GetReflectivity( Vector &value )
{
	value = CachedEntry( *this ).reflectivity;
}

bool CMaterial::GetPropertyFlag( MaterialPropertyTypes_t type )
{
	const auto &state = CachedEntry( *this );
	const uint32 flags = state.Flags( state.flags2 );
	switch ( type )
	{
	case MATERIAL_PROPERTY_NEEDS_LIGHTMAP:
		return ( flags & ( MATERIAL_VAR2_LIGHTING_LIGHTMAP | MATERIAL_VAR2_LIGHTING_BUMPED_LIGHTMAP ) ) != 0;
	case MATERIAL_PROPERTY_NEEDS_BUMPED_LIGHTMAPS:
		return ( flags & MATERIAL_VAR2_LIGHTING_BUMPED_LIGHTMAP ) != 0;
	default:
		return false;
	}
}

bool CMaterial::IsTwoSided()
{
	return GetMaterialVarFlag( MATERIAL_VAR_NOCULL );
}

void CMaterial::SetShader( const char *name )
{
	KeyValuesAD keys( new KeyValues( name ) );
	SetShaderAndParams( keys );
}

int CMaterial::GetNumPasses()
{
	return CachedEntry( *this ).Info().numPasses;
}

int CMaterial::GetTextureMemoryBytes()
{
	int bytes = 0;
	for ( IMaterialVar *var : CachedEntry( *this ).Selected() )
	{
		if ( var->IsTexture() )
			bytes += var->GetTextureValue()->GetApproximateVidMemBytes();
	}
	return bytes;
}

void CMaterial::Refresh()
{
	if ( m_State->isError )
		return;
	CMaterialEdit edit;
	edit.FlushBufferedPrimitives();
	CMaterialWalk walk;
	m_State->Uncache();
	CMaterialRegistry::Precache( *this );
}

bool CMaterial::NeedsLightmapBlendAlpha()
{
	const auto &state = CachedEntry( *this );
	return ( state.Flags( state.flags2 ) & MATERIAL_VAR2_BLEND_WITH_LIGHTMAP_ALPHA ) != 0;
}

bool CMaterial::NeedsSoftwareLighting()
{
	const auto &state = CachedEntry( *this );
	return ( state.Flags( state.flags2 ) & MATERIAL_VAR2_NEEDS_SOFTWARE_LIGHTING ) != 0;
}

int CMaterial::ShaderParamCount() const
{
	return CMaterialRegistry::Get( ResolvedMaterial( const_cast<CMaterial &>( *this ) ) ).Selected().Count();
}

IMaterialVar **CMaterial::GetShaderParams()
{
	return CMaterialRegistry::Get( ResolvedMaterial( *this ) ).Selected().Base();
}

bool CMaterial::IsErrorMaterial() const
{
	return m_State->isError || m_State->failed || ( m_State->page && m_State->page->IsErrorMaterial() );
}

void CMaterial::SetUseFixedFunctionBakedLighting( bool enable )
{
	auto &state = CMaterialRegistry::Get( ResolvedMaterial( *this ) );
	const uint32 bit = MATERIAL_VAR2_USE_FIXED_FUNCTION_BAKED_LIGHTING;
	const uint32 flags = state.Flags( state.flags2 );
	SetFlagVar( Param( state.Selected(), state.flags2 ), enable ? flags | bit : flags & ~bit );
	SetFlagVar( Param( state.Selected(), state.flagsDefined2 ), state.Flags( state.flagsDefined2 ) | bit );
}

float CMaterial::GetAlphaModulation()
{
	auto &state = CMaterialRegistry::Get( ResolvedMaterial( *this ) );
	IMaterialVar *var = Param( state.Selected(), state.alpha );
	return var ? var->GetFloatValueFast() : 1.0f;
}

void CMaterial::GetColorModulation( float *r, float *g, float *b )
{
	auto &state = CMaterialRegistry::Get( ResolvedMaterial( *this ) );
	IMaterialVar *var = Param( state.Selected(), state.color );
	*r = var ? var->GetVecValueFast()[0] : 1.0f;
	*g = var ? var->GetVecValueFast()[1] : 1.0f;
	*b = var ? var->GetVecValueFast()[2] : 1.0f;
}

void CMaterial::SetShaderAndParams( KeyValues *keys )
{
	CMaterialEdit edit;
	edit.FlushBufferedPrimitives();
	CMaterialWalk walk;
	KeyValues *copy = keys ? keys->MakeCopy() : nullptr;
	m_State->Uncache();
	DeleteKeys( m_State->definition );
	m_State->definition = copy;
	CMaterialRegistry::Precache( *this );
}

const char *CMaterial::GetShaderName() const
{
	const auto &state = CMaterialRegistry::Get( ResolvedMaterial( const_cast<CMaterial &>( *this ) ) );
	return state.shader ? state.shader->GetName() : "shader_error";
}

void CMaterial::DeleteIfUnreferenced()
{
	s_Materials.Delete( *this );
}

bool CMaterial::IsSpriteCard()
{
	const auto &state = CMaterialRegistry::Get( ResolvedMaterial( *this ) );
	return ( state.Flags( state.flags2 ) & MATERIAL_VAR2_IS_SPRITECARD ) != 0;
}

void CMaterial::CallBindProxy( void *proxyData )
{
	CMaterialRegistry::Get( ResolvedMaterial( *this ) ).proxies.Bind( proxyData );
}

IMaterial *CMaterial::CheckProxyReplacement( void * )
{
	return CMaterialRegistry::Get( ResolvedMaterial( *this ) ).proxies.Replacement( *this );
}

void CMaterial::RefreshPreservingMaterialVars()
{
	if ( m_State->page )
	{
		m_State->page->RefreshPreservingMaterialVars();
		return;
	}
	if ( m_State->failed && !m_State->shader )
	{
		Refresh();
		return;
	}
	CMaterialEdit edit;
	edit.FlushBufferedPrimitives();
	m_State->ClearSnapshots();
	m_State->ready = false;
	m_State->failed = false;
	CMaterialRegistry::Precache( *this );
}

bool CMaterial::WasReloadedFromWhitelist()
{
	return m_State->fromWhitelist || ( m_State->page && m_State->page->WasReloadedFromWhitelist() );
}

bool CMaterial::IsPrecached() const
{
	return m_State->ready || ( m_State->page && m_State->page->IsPrecached() );
}

void CMaterial::GetLowResColorSample( float s, float t, float *color ) const
{
	ITexture *texture = CachedEntry( const_cast<CMaterial &>( *this ) ).representative;
	if ( texture )
		texture->GetLowResColorSample( s, t, color );
	else
		color[0] = color[1] = color[2] = 0.0f;
}

namespace
{
bool ReadPreview( const IMaterial &material, CUtlBuffer &data, CVtfReader &reader )
{
	auto &state = CachedEntry( const_cast<IMaterial &>( material ) );
	if ( state.representative && ( state.representative->IsProcedural() || state.representative->IsRenderTarget() ) )
		return false;
	const char *name =
	    state.representative && !state.representative->IsError() ? state.representative->GetName() : material.GetName();
	char path[kMaterialNameLength + 16];
	const char *pathId = FormatMaterialAssetPath( name, "vtf", path, sizeof( path ) );
	return g_pFullFileSystem->ReadFile( path, pathId, data ) && !reader.Load( data.Base(), data.TellMaxPut() );
}
} // namespace

PreviewImageRetVal_t CMaterial::GetPreviewImageProperties( int *width, int *height, ImageFormat *format,
                                                           bool *translucent ) const
{
	CUtlBuffer data;
	CVtfReader reader;
	if ( !ReadPreview( *this, data, reader ) )
	{
		*width = *height = 0;
		*format = IMAGE_FORMAT_RGBA8888;
		*translucent = false;
		return MATERIAL_NO_PREVIEW_IMAGE;
	}
	const auto &info = reader.GetInfo();
	*width = info.m_nWidth;
	*height = info.m_nHeight;
	*format = info.m_Format;
	*translucent = ( info.m_nFlags & ( TEXTUREFLAGS_ONEBITALPHA | TEXTUREFLAGS_EIGHTBITALPHA ) ) != 0;
	return MATERIAL_PREVIEW_IMAGE_OK;
}

PreviewImageRetVal_t CMaterial::GetPreviewImage( unsigned char *dst, int width, int height, ImageFormat format ) const
{
	CUtlBuffer data;
	CVtfReader reader;
	if ( !ReadPreview( *this, data, reader ) )
		return MATERIAL_NO_PREVIEW_IMAGE;
	const auto &info = reader.GetInfo();
	if ( info.m_nWidth != width || info.m_nHeight != height )
		return MATERIAL_PREVIEW_IMAGE_BAD;
	const VtfBytes_t image = reader.GetImage( 0, 0, 0 );
	if ( !image.m_pData )
		return MATERIAL_PREVIEW_IMAGE_BAD;
	if ( info.m_Format == format )
	{
		memcpy( dst, image.m_pData, image.m_nSize / info.m_nDepth );
		return MATERIAL_PREVIEW_IMAGE_OK;
	}
	return ShaderUtil()->ConvertImageFormat( const_cast<unsigned char *>( image.m_pData ), info.m_Format, dst, format,
	                                         width, height ) ?
	    MATERIAL_PREVIEW_IMAGE_OK :
	    MATERIAL_PREVIEW_IMAGE_BAD;
}

void CMaterialSystem::DebugPrintUsedMaterials( const char *search, bool verbose )
{
	for ( auto h = FirstMaterial(); h != InvalidMaterial(); h = NextMaterial( h ) )
	{
		IMaterial *material = GetMaterial( h );
		const auto &state = CMaterialRegistry::Get( *material );
		if ( state.references > 0 && MatchesReloadFilter( state.name, search ) )
		{
			Msg( "%s\n", state.name );
			if ( verbose )
				Msg( "  shader %s, references %d, texture group %s\n", material->GetShaderName(),
				     static_cast<int>( state.references ), material->GetTextureGroupName() );
		}
	}
}

void CMaterialSystem::ToggleSuppressMaterial( const char *name )
{
	IMaterial *material = FindMaterial( name, TEXTURE_GROUP_OTHER, false );
	if ( !material->IsErrorMaterial() )
		material->SetMaterialVarFlag( MATERIAL_VAR_NO_DRAW, !material->GetMaterialVarFlag( MATERIAL_VAR_NO_DRAW ) );
}

void CMaterialSystem::ToggleDebugMaterial( const char *name )
{
	IMaterial *material = FindMaterial( name, TEXTURE_GROUP_OTHER, false );
	if ( !material->IsErrorMaterial() )
		material->SetMaterialVarFlag( MATERIAL_VAR_DEBUG, !material->GetMaterialVarFlag( MATERIAL_VAR_DEBUG ) );
}

void CMaterialSystem::UncacheAllMaterials()
{
	CMaterialEdit edit;
	edit.FlushBufferedPrimitives();
	{
		CMaterialWalk walk;
		for ( auto h = FirstMaterial(); h != InvalidMaterial(); h = NextMaterial( h ) )
		{
			auto &state = CMaterialRegistry::Get( *GetMaterial( h ) );
			if ( !state.isError )
				state.Uncache();
		}
	}
	CollectUnusedTextures();
}

void CMaterialSystem::UncacheUnusedMaterials( bool recompute )
{
	CMaterialEdit edit;
	edit.FlushBufferedPrimitives();
	bool uncached = false;
	{
		CMaterialWalk walk;
		// Releasing the subrect can make its page eligible in this same collection.
		for ( const bool subrect : { true, false } )
		{
			for ( auto h = FirstMaterial(); h != InvalidMaterial(); h = NextMaterial( h ) )
			{
				auto &state = CMaterialRegistry::Get( *GetMaterial( h ) );
				if ( !state.isError && state.varsReady && state.references <= 0 &&
				     ( state.page != nullptr ) == subrect )
				{
					uncached = true;
					state.Uncache();
				}
			}
		}
	}
	if ( recompute && uncached )
		RecomputeMaterialSnapshots();
	CollectUnusedTextures();
}

void CMaterialSystem::CacheUsedMaterials()
{
	CMaterialEdit edit;
	CMaterialWalk walk;
	for ( auto h = FirstMaterial(); h != InvalidMaterial(); h = NextMaterial( h ) )
	{
		IMaterial &material = *GetMaterial( h );
		if ( CMaterialRegistry::Get( material ).references > 0 )
			CMaterialRegistry::Precache( material );
	}
}

void CMaterialSystem::ReloadMaterials( const char *filter )
{
	CMaterialEdit edit;
	edit.FlushBufferedPrimitives();
	CMaterialWalk walk;
	KeyValuesSystem()->InvalidateCache();
	for ( auto h = FirstMaterial(); h != InvalidMaterial(); h = NextMaterial( h ) )
	{
		IMaterial *material = GetMaterial( h );
		auto &state = CMaterialRegistry::Get( *material );
		if ( !state.isError && MatchesReloadFilter( state.name, filter ) )
		{
			const bool cached = state.ready || state.references > 0;
			const bool vars = state.varsReady;
			const VertexFormat_t format = state.producerInfo.vertexFormat;
			state.Uncache();
			if ( cached )
				CMaterialRegistry::Precache( *material );
			else if ( vars )
				CMaterialRegistry::EnsureVars( *material );
			if ( format && state.producerInfo.vertexFormat && format != state.producerInfo.vertexFormat )
				WarnMaterialOnce( state.name, "vertex format changed after reload; rebuild map geometry" );
		}
	}
}

uint64 CMaterialSystem::GetMaterialVarGeneration() const
{
	return s_MaterialVarGeneration;
}

IMaterial *CMaterialSystem::CreateMaterial( const char *name, KeyValues *keys )
{
	char normalized[kMaterialNameLength];
	if ( !NormalizeMaterialName( name, normalized ) )
	{
		DeleteKeys( keys );
		ErrorMaterial().IncrementReferenceCount();
		return &ErrorMaterial();
	}
	CMaterial *material = s_Materials.Add( normalized, TEXTURE_GROUP_OTHER, true, keys, MATERIAL_FINDCONTEXT_NONE );
	if ( !material )
		material = s_Materials.m_Error;
	material->IncrementReferenceCount();
	// A procedural identity can outlive the immediate scope that creates it and enter an opaque draw.
	if ( !CMaterialVarBank::InReplay() )
		CMaterialRegistry::Precache( *material );
	return material;
}

IMaterial *CMaterialSystem::FindProceduralMaterial( const char *name, const char *group, KeyValues *keys )
{
	char normalized[kMaterialNameLength];
	if ( !NormalizeMaterialName( name, normalized ) )
	{
		DeleteKeys( keys );
		return &ErrorMaterial();
	}
	if ( CMaterial *material = s_Materials.Find( normalized, true ) )
	{
		DeleteKeys( keys );
		if ( !CMaterialVarBank::InReplay() )
			CMaterialRegistry::Precache( *material );
		return material;
	}
	CMaterial *material = s_Materials.Add( normalized, group, true, keys, MATERIAL_FINDCONTEXT_NONE );
	if ( material && !CMaterialVarBank::InReplay() )
		CMaterialRegistry::Precache( *material );
	return material ? material : &ErrorMaterial();
}

IMaterial *CMaterialSystem::FindMaterial( const char *name, const char *group, bool complain, const char *prefix )
{
	return FindMaterialEx( name, group, MATERIAL_FINDCONTEXT_NONE, complain, prefix );
}

IMaterial *CMaterialSystem::FindMaterialEx( const char *name, const char *group, int context, bool complain,
                                            const char *prefix )
{
	char normalized[kMaterialNameLength];
	if ( !NormalizeMaterialName( name, normalized ) )
	{
		if ( complain )
			WarnMaterialOnce( name ? name : "", "invalid material path", prefix ? prefix : "" );
		return &ErrorMaterial();
	}

	CMaterial *material = s_Materials.Find( normalized, false );
	if ( !material )
		material = s_Materials.Add( normalized, group, false, nullptr, context );
	if ( !material )
		return &ErrorMaterial();
	auto &state = CMaterialRegistry::Get( *material );
	if ( CMaterialRegistry::EnsureVars( *material ) )
	{
		if ( !IsRenderOwner() )
			CMaterialRegistry::Precache( *material );
		return material;
	}
	if ( complain && state.loadFailure )
		WarnMaterialOnce( normalized, state.loadFailure, prefix ? prefix : "" );
	return &ErrorMaterial();
}

bool CMaterialSystem::IsMaterialLoaded( const char *name )
{
	char normalized[kMaterialNameLength];
	if ( !NormalizeMaterialName( name, normalized ) )
		return false;
	const CMaterial *material = s_Materials.Find( normalized, false );
	return material && !material->IsErrorMaterial();
}

MaterialHandle_t CMaterialSystem::FirstMaterial() const
{
	return s_Materials.First();
}

MaterialHandle_t CMaterialSystem::NextMaterial( MaterialHandle_t h ) const
{
	return s_Materials.Next( h );
}

MaterialHandle_t CMaterialSystem::InvalidMaterial() const
{
	return kInvalidMaterial;
}

IMaterial *CMaterialSystem::GetMaterial( MaterialHandle_t h ) const
{
	return s_Materials.At( h );
}

int CMaterialSystem::GetNumMaterials() const
{
	return s_Materials.Count();
}
} // namespace materialsystem_mod
