// Resolve mounted material definitions, includes and shader fallbacks.
#include "material_internal.h"

#include "filesystem_passthru.h"
#include "materialsystem/imaterial.h"
#include "tier1/KeyValues.h"
#include "tier1/strtools.h"

namespace materialsystem_mod
{
namespace
{
// These are names of flag bits, not shader parameter indices.
constexpr const char *kMaterialFlags[] = {
    "$debug",
    "$no_fullbright",
    "$no_draw",
    "$use_in_fillrate_mode",
    "$vertexcolor",
    "$vertexalpha",
    "$selfillum",
    "$additive",
    "$alphatest",
    "$multipass",
    "$znearer",
    "$model",
    "$flat",
    "$nocull",
    "$nofog",
    "$ignorez",
    "$decal",
    "$envmapsphere",
    "$noalphamod",
    "$envmapcameraspace",
    "$basealphaenvmapmask",
    "$translucent",
    "$normalmapalphaenvmapmask",
    "$softwareskin",
    "$opaquetexture",
    "$envmapmode",
    "$nodecal",
    "$halflambert",
    "$wireframe",
    "$allowalphatocoverage",
    "$ignore_alpha_modulation",
};
static_assert( ( 1u << ( ARRAYSIZE( kMaterialFlags ) - 1 ) ) == MATERIAL_VAR_IGNORE_ALPHA_MODULATION );

bool HasMountQualifier( const char *path )
{
	return path[0] == '/' && path[1] == '/';
}

const char *MaterialMountContents( const char *path )
{
	if ( !HasMountQualifier( path ) )
		return path;
	const char *separator = strchr( path + 2, '/' );
	return separator ? separator + 1 : "";
}

bool NormalizeMountedPath( const char *name, char *out, int capacity )
{
	if ( !name )
		return false;
	const char *start = name;
	while ( *name == '/' || *name == '\\' )
		++name;
	const int prefix = name - start == 2 ? 2 : 0;
	if ( !*name || V_strlen( name ) >= capacity - prefix || strchr( name, ':' ) )
		return false;
	char *contents = out + prefix;
	V_strncpy( contents, name, capacity - prefix );
	V_FixSlashes( contents, '/' );
	V_strlower( contents );
	if ( prefix )
		out[0] = out[1] = '/';
	return V_RemoveDotSlashes( contents, '/' ) && *contents;
}

// KeyValues invokes the filesystem again for its own #include and #base directives. Bound that
// expansion as well as material-level patch recursion and record both for whitelist reloads.
constexpr int kMaxIncludeReads = 64;

class CVmtFilesystem final : public CFileSystemPassThru
{
public:
	CVmtFilesystem( IFileSystem &fs, VmtFiles &files ) : m_Files( files ) { InitPassThru( &fs, false ); }

	FileHandle_t Open( const char *name, const char *options, const char * ) override
	{
		char path[kMaterialNameLength + 16];
		if ( ++m_Reads > kMaxIncludeReads || !NormalizeMountedPath( name, path, sizeof( path ) ) ||
		     V_strncmp( MaterialMountContents( path ), "materials/", 10 ) )
		{
			m_Failed = true;
			return FILESYSTEM_INVALID_HANDLE;
		}

		const FileNameHandle_t identity = FindOrAddFileName( path );
		if ( !m_Files.HasElement( identity ) )
			m_Files.AddToTail( identity );
		const char *pathId = HasMountQualifier( path ) ? nullptr : "GAME";
		const FileHandle_t file = CFileSystemPassThru::Open( path, options, pathId );
		m_Failed |= file == FILESYSTEM_INVALID_HANDLE;
		return file;
	}

	// The SDK passthrough swaps these two arguments; KeyValues needs room for its terminators.
	void *AllocOptimalReadBuffer( FileHandle_t file, unsigned size, unsigned offset ) override
	{
		return m_pFileSystemPassThru->AllocOptimalReadBuffer( file, size, offset );
	}

	bool Failed() const { return m_Failed; }

private:
	VmtFiles &m_Files;
	int m_Reads = 0;
	bool m_Failed = false;
};

void ApplyPatch( KeyValues &dst, KeyValues &src, bool replaceOnly, bool skipInclude = false )
{
	for ( KeyValues *key = src.GetFirstSubKey(); key; key = key->GetNextKey() )
	{
		const char *name = key->GetName();
		if ( skipInclude && !V_stricmp( name, "$include" ) )
			continue;
		KeyValues *target = dst.FindKey( key->GetNameSymbol() );
		if ( !target )
		{
			if ( !replaceOnly )
				dst.AddSubKey( key->MakeCopy() );
			continue;
		}

		const auto type = key->GetDataType();
		if ( type == KeyValues::TYPE_NONE )
		{
			if ( !replaceOnly && target->GetDataType() != KeyValues::TYPE_NONE )
				target->Clear();
			ApplyPatch( *target, *key, replaceOnly );
			continue;
		}

		target->Clear();
		switch ( type )
		{
		case KeyValues::TYPE_STRING:
			target->SetString( nullptr, key->GetString() );
			break;
		case KeyValues::TYPE_WSTRING:
			target->SetWString( nullptr, key->GetWString() );
			break;
		case KeyValues::TYPE_INT:
			target->SetInt( nullptr, key->GetInt() );
			break;
		case KeyValues::TYPE_UINT64:
			target->SetUint64( nullptr, key->GetUint64() );
			break;
		case KeyValues::TYPE_FLOAT:
			target->SetFloat( nullptr, key->GetFloat() );
			break;
		case KeyValues::TYPE_PTR:
			target->SetPtr( nullptr, key->GetPtr() );
			break;
		case KeyValues::TYPE_COLOR:
			target->SetColor( nullptr, key->GetColor() );
			break;
		default:
			break;
		}
	}
}

struct VmtParent
{
	const char *name;
	const VmtParent *parent;
};

KeyValues *ResolveVmt( CVmtFilesystem &fs, const char *name, const VmtParent *parent, KeyValues *definition )
{
	for ( const VmtParent *it = parent; it; it = it->parent )
	{
		if ( !V_stricmp( it->name, name ) )
			return nullptr;
	}

	KeyValues *keys = definition ? definition->MakeCopy() : new KeyValues( "" );
	if ( !definition )
	{
		char path[kMaterialNameLength + 16];
		const char *pathId = FormatMaterialAssetPath( name, "vmt", path, sizeof( path ) );
		if ( !keys->LoadFromFile( &fs, path, pathId ) || fs.Failed() || !*keys->GetName() )
		{
			keys->deleteThis();
			return nullptr;
		}
	}

	const bool patch = !V_stricmp( keys->GetName(), "patch" );
	const KeyValues *includeKey = keys->FindKey( "$include" );
	if ( patch && !includeKey )
		includeKey = keys->FindKey( "include" );
	if ( !patch && !includeKey )
		return keys;

	KeyValuesAD guard( keys );
	char include[kMaterialNameLength];
	const char *path =
	    patch ? keys->GetString( includeKey ? includeKey->GetName() : "include" ) : keys->GetString( "$include" );
	if ( !NormalizeMaterialName( path, include ) )
		return nullptr;

	const VmtParent node{ name, parent };
	KeyValues *base = ResolveVmt( fs, include, &node, nullptr );
	if ( !base )
		return nullptr;
	if ( patch )
	{
		if ( KeyValues *insert = FindVmtBlock( *keys, "insert" ) )
			ApplyPatch( *base, *insert, false );
		if ( KeyValues *replace = FindVmtBlock( *keys, "replace" ) )
			ApplyPatch( *base, *replace, true );
	}
	else
	{
		base->SetName( keys->GetName() );
		ApplyPatch( *base, *keys, false, true );
	}
	return base;
}

KeyValues *FindConditionBlock( KeyValues &root, const char *shader, const char *condition )
{
	if ( KeyValues *block = FindVmtBlock( root, condition ) )
		return block;
	char name[kMaterialNameLength];
	V_snprintf( name, sizeof( name ), "%s_%s", shader, condition );
	return FindVmtBlock( root, name );
}

bool GpuCondition( const char *key, int length, int gpuLevel, bool &enabled )
{
	if ( length == 6 && !V_strnicmp( key, "GPU>=", 5 ) && key[5] >= '1' && key[5] <= '3' )
		enabled = gpuLevel >= key[5] - '0';
	else if ( length == 5 && !V_strnicmp( key, "GPU<", 4 ) && key[4] >= '1' && key[4] <= '3' )
		enabled = gpuLevel < key[4] - '0';
	else
		return false;
	return true;
}
} // namespace

const char *FormatMaterialAssetPath( const char *name, const char *extension, char *out, int capacity )
{
	const bool qualified = HasMountQualifier( name );
	V_snprintf( out, capacity, "%s%s.%s", qualified ? "" : "materials/", name, extension );
	return qualified ? nullptr : "GAME";
}

bool NormalizeMaterialName( const char *name, char ( &out )[kMaterialNameLength] )
{
	if ( !NormalizeMountedPath( name, out, sizeof( out ) ) )
		return false;
	if ( HasMountQualifier( out ) && V_strncmp( MaterialMountContents( out ), "materials/", 10 ) )
		return false;
	if ( !V_strncmp( out, "materials/", 10 ) )
		memmove( out, out + 10, V_strlen( out + 10 ) + 1 );
	const int length = V_strlen( out );
	if ( length >= 4 && !V_strcmp( out + length - 4, ".vmt" ) )
		out[length - 4] = '\0';
	return *out && V_strcmp( out, "." ) && V_strcmp( out, ".." );
}

KeyValues *LoadVmt( IFileSystem &fs, const char *name, VmtFiles &files, KeyValues *definition )
{
	CVmtFilesystem tracked( fs, files );
	return ResolveVmt( tracked, name, nullptr, definition );
}

KeyValues *FindVmtBlock( KeyValues &root, const char *name )
{
	KeyValues *block = root.FindKey( name );
	return block && block->GetDataType() == KeyValues::TYPE_NONE ? block : nullptr;
}

KeyValues *VmtFallbackBlock( KeyValues &root, const char *shader, const VmtCaps &caps )
{
	const int dx = caps.dxLevel;
	const bool sm2b = dx >= 90 && caps.pixelShaders2b;

	const struct
	{
		const char *name;
		bool enabled;
	} conditions[] = {
	    { "GPU<1", caps.gpuLevel < 1 },
	    { "GPU<2", caps.gpuLevel < 2 },
	    { "GPU>=1", caps.gpuLevel >= 1 },
	    { "GPU>=2", caps.gpuLevel >= 2 },
	    { "<DX90", dx < 90 },
	    { "<DX95", dx < 95 },
	    { "<DX90_20b", !sm2b },
	    { ">=DX90_20b", sm2b },
	    { "<=DX90", dx <= 90 },
	    { ">=DX90", dx >= 90 },
	    { ">DX90", dx > 90 },
	    { "hdr_dx9", caps.hdr },
	    { "hdr", caps.hdr },
	    { "ldr", !caps.hdr },
	    { "srgb", caps.srgb },
	    { "dx9", dx >= 90 },
	};

	for ( const auto &test : conditions )
	{
		if ( test.enabled )
		{
			if ( KeyValues *block = FindConditionBlock( root, shader, test.name ) )
				return block;
		}
	}
	return nullptr;
}

const char *VmtParameterName( const char *key, const VmtCaps &caps )
{
	const char *question = strchr( key, '?' );
	if ( question && question != key )
	{
		const bool invert = *key == '!';
		const char *test = key + invert;
		const auto len = static_cast<int>( question - test );
		bool active;
		if ( len == 3 && !V_strnicmp( test, "hdr", 3 ) )
			active = caps.hdr;
		else if ( len == 3 && !V_strnicmp( test, "ldr", 3 ) )
			active = !caps.hdr;
		else if ( len == 4 && !V_strnicmp( test, "srgb", 4 ) )
			active = caps.srgb;
		else if ( len == 7 && !V_strnicmp( test, "lowfill", 7 ) )
			active = caps.lowFill;
		else if ( len == 3 && !V_strnicmp( test, "360", 3 ) )
			active = false;
		else if ( !GpuCondition( test, len, caps.gpuLevel, active ) )
			return nullptr;
		if ( active == invert )
			return nullptr;
		key = question + 1;
	}
	key += strspn( key, " \t\r\n" );
	return *key && *key != '%' ? key : nullptr;
}

int MaterialFlagCount()
{
	return ARRAYSIZE( kMaterialFlags );
}

const char *MaterialFlagName( int index )
{
	return index >= 0 && index < MaterialFlagCount() ? kMaterialFlags[index] : "";
}

uint32 VmtMaterialFlag( const char *key )
{
	for ( int i = 0; i < MaterialFlagCount(); ++i )
	{
		if ( !V_stricmp( key, kMaterialFlags[i] ) )
			return 1u << i;
	}
	return 0;
}
} // namespace materialsystem_mod
