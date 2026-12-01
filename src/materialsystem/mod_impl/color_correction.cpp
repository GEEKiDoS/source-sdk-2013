// Own color lookup contents, weights and upload lifetimes.

#include "texture_internal.h"
#include "mod_queue.h"
#include "filesystem.h"
#include "tier1/utlbuffer.h"

namespace materialsystem_mod
{
namespace
{
constexpr auto kDefault = static_cast<ColorCorrectionHandle_t>( -1 );
constexpr auto kDuplicate = static_cast<ColorCorrectionHandle_t>( 0xfffffffeu );
constexpr int kSide = 32;
constexpr int kColors = kSide * kSide * kSide;
constexpr int kSlots = 4;
constexpr int kProducer = 0, kReplay = 1;

class CLookupRegenerator final : public ITextureRegenerator
{
public:
	void RegenerateTextureBits( ITexture *, IVTFTexture *vtf, Rect_t * ) override
	{
		auto *dst = vtf->ImageData();
		for ( const auto &color : m_Colors )
		{
			*dst++ = color.b;
			*dst++ = color.g;
			*dst++ = color.r;
			*dst++ = 255;
		}
	}

	void Release() override { delete this; }

	color24 m_Colors[kColors];
};

struct Lookup
{
	ColorCorrectionHandle_t handle;
	CTexture *texture = nullptr;
	CLookupRegenerator *regenerator = nullptr;
	color24 edit[kColors];
	float weights[2]{ 1.0f, 1.0f };
	bool resettable[2]{ true, true };
	bool locked = false, warned = false;
};

// Main changes the lookup list only at quiescence. Each bank's weights and order belong to its recording owner.
CUtlVector<Lookup *> s_Lookups;
CUtlVector<Lookup *> s_Order[2];
bool s_Dirty[2]{};
thread_local bool s_ReplayingPacket;

Lookup *FindLookup( ColorCorrectionHandle_t handle )
{
	for ( auto *lookup : s_Lookups )
		if ( lookup->handle == handle )
			return lookup;
	return nullptr;
}

int ColorIndex( RGBX5551_t color )
{
	return color.r + kSide * ( color.g + kSide * color.b );
}

ColorCorrectionHandle_t LookupHandle( const char *name )
{
	return reinterpret_cast<ColorCorrectionHandle_t>( g_pFullFileSystem->FindOrAddFileName( name ) );
}

const CUtlVector<Lookup *> &OrderedLookups( int bank )
{
	auto &order = s_Order[bank];
	if ( s_Dirty[bank] )
	{
		s_Dirty[bank] = false;
		// Stable in creation order for equal weights; the first four entries are the shader's slots.
		for ( int i = 0; i < s_Lookups.Count(); ++i )
		{
			auto *entry = s_Lookups[i];
			int pos = i;
			while ( pos > 0 && order[pos - 1]->weights[bank] < entry->weights[bank] )
			{
				order[pos] = order[pos - 1];
				--pos;
			}
			order[pos] = entry;
		}
	}
	return order;
}

int ActiveCount( int bank )
{
	const auto &order = OrderedLookups( bank );
	int count = 0;
	while ( count < kSlots && count < order.Count() && order[count]->weights[bank] > 0.0f )
		++count;
	return count;
}

bool IsImmediate()
{
	return MaterialSystem().IsRenderThreadSafe();
}

int ReadBank()
{
	return IsImmediate() ? kReplay : kProducer;
}

template <typename Payload>
void Queue( PacketTag tag, const Payload &payload )
{
	auto &frame = ProducerFrame();
	*static_cast<Payload *>( AppendPacket( frame, tag, sizeof( Payload ) ) ) = payload;
}

void DropLookup( Lookup &lookup )
{
	lookup.texture->Release();
	lookup.texture->DeleteIfUnreferenced();
	delete &lookup;
}
} // namespace

struct CColorCorrectionSystem::State
{
	ColorCorrectionHandle_t m_Unnamed = 0;
	float m_DefaultWeight[2]{};
	bool m_Enabled[2]{ true, true };
};

CColorCorrectionSystem::CColorCorrectionSystem() : m_State( new State ) {}

CColorCorrectionSystem::~CColorCorrectionSystem()
{
	delete m_State;
}

IColorCorrectionSystem &ColorCorrectionInterface()
{
	static CColorCorrectionSystem system;
	return system;
}

ITexture *ActiveColorCorrectionTexture( int slot )
{
	const auto &order = OrderedLookups( kReplay );
	return order.IsValidIndex( slot ) && order[slot]->weights[kReplay] > 0.0f ? order[slot]->texture : nullptr;
}

void CColorCorrectionSystem::Init()
{
	m_State->m_Unnamed = LookupHandle( "unnamed" );
}

void CColorCorrectionSystem::Shutdown()
{
	for ( auto *lookup : s_Lookups )
		DropLookup( *lookup );
	s_Lookups.Purge();
	s_Order[kProducer].Purge();
	s_Order[kReplay].Purge();
	s_Dirty[kProducer] = s_Dirty[kReplay] = false;
	*m_State = {};
}

ColorCorrectionHandle_t CColorCorrectionSystem::AddLookup( const char *name )
{
	const auto handle = LookupHandle( name );
	if ( handle == kDefault )
		return handle;
	MaterialTransaction transaction;
	if ( FindLookup( handle ) )
		return kDuplicate;

	const uint32 flags = TEXTUREFLAGS_NOMIP | TEXTUREFLAGS_NOLOD | TEXTUREFLAGS_SINGLECOPY |
	    TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT | TEXTUREFLAGS_CLAMPU | TEXTUREFLAGS_NODEBUGOVERRIDE;
	char textureName[64];
	V_snprintf( textureName, sizeof( textureName ), "__color_correction_%llx",
	    static_cast<unsigned long long>( handle ) );
	auto &texture = MakeProceduralTexture( textureName, TEXTURE_GROUP_OTHER, { kSide, kSide, kSide },
	    IMAGE_FORMAT_BGRX8888, flags );
	auto *lookup = new Lookup;
	lookup->handle = handle;
	lookup->texture = &texture;
	lookup->regenerator = new CLookupRegenerator;
	texture.AddRef();
	texture.SetTextureRegenerator( lookup->regenerator );
	s_Lookups.AddToTail( lookup );
	for ( int bank = 0; bank < 2; ++bank )
	{
		s_Order[bank].AddToTail( lookup );
		s_Dirty[bank] = true;
	}
	lookup->locked = true;
	ResetLookup( handle );
	lookup->locked = false;
	ReplayColorCorrectionUpload( handle, lookup->edit );
	return handle;
}

bool CColorCorrectionSystem::RemoveLookup( ColorCorrectionHandle_t handle )
{
	MaterialTransaction transaction;
	if ( auto *lookup = FindLookup( handle ) )
	{
		s_Lookups.FindAndRemove( lookup );
		for ( int bank = 0; bank < 2; ++bank )
			s_Order[bank].FindAndRemove( lookup );
		DropLookup( *lookup );
		return true;
	}
	return false;
}

void CColorCorrectionSystem::SetLookupWeight( ColorCorrectionHandle_t handle, float weight )
{
	const bool immediate = IsImmediate();
	auto *lookup = handle == kDefault ? nullptr : FindLookup( handle );
	if ( handle != kDefault && !lookup )
		return;
	const int bank = immediate ? kReplay : kProducer;
	if ( handle == kDefault )
		m_State->m_DefaultWeight[bank] = weight;
	else
	{
		// Multiple client volumes can contribute to one LUT in the same frame; retain the strongest.
		if ( weight <= lookup->weights[bank] )
			return;
		lookup->weights[bank] = weight;
		s_Dirty[bank] = true;
	}
	if ( !immediate )
		Queue( PacketTag::ColorCorrectionWeight, packet::LookupWeight{ handle, weight } );
	else if ( !s_ReplayingPacket && ThreadInMainThread() )
	{
		if ( lookup )
		{
			lookup->weights[kProducer] = weight;
			s_Dirty[kProducer] = true;
		}
		else
			m_State->m_DefaultWeight[kProducer] = weight;
	}
}

float CColorCorrectionSystem::GetLookupWeight( ColorCorrectionHandle_t handle )
{
	const int bank = ReadBank();
	if ( handle == kDefault )
		return m_State->m_DefaultWeight[bank];
	const auto *lookup = FindLookup( handle );
	return lookup ? lookup->weights[bank] : 0.0f;
}

float CColorCorrectionSystem::GetLookupWeight( int index )
{
	const int bank = ReadBank();
	if ( index == -1 )
		return m_State->m_DefaultWeight[bank];
	const auto &order = OrderedLookups( bank );
	return order.IsValidIndex( index ) ? order[index]->weights[bank] : 0.0f;
}

void CColorCorrectionSystem::LockLookup()
{
	if ( !FindLookup( m_State->m_Unnamed ) )
		AddLookup( "unnamed" );
	LockLookup( m_State->m_Unnamed );
}

void CColorCorrectionSystem::LockLookup( ColorCorrectionHandle_t handle )
{
	if ( auto *lookup = FindLookup( handle ) )
	{
		Assert( !lookup->locked );
		lookup->locked = true;
	}
}

void CColorCorrectionSystem::UnlockLookup()
{
	UnlockLookup( m_State->m_Unnamed );
}

void CColorCorrectionSystem::UnlockLookup( ColorCorrectionHandle_t handle )
{
	auto *lookup = FindLookup( handle );
	if ( !lookup )
		return;
	Assert( lookup->locked );
	lookup->locked = false;
	if ( IsImmediate() )
		ReplayColorCorrectionUpload( handle, lookup->edit );
	else
	{
		auto &frame = ProducerFrame();
		const auto data = CopyFrameBytes( frame, lookup->edit, sizeof( lookup->edit ), alignof( color24 ) );
		Queue( PacketTag::ColorCorrectionUpload, packet::LookupUpload{ handle, data } );
	}
}

void CColorCorrectionSystem::SetLookup( RGBX5551_t color, color24 value )
{
	SetLookup( m_State->m_Unnamed, color, value );
}

void CColorCorrectionSystem::SetLookup( ColorCorrectionHandle_t handle, RGBX5551_t color, color24 value )
{
	if ( auto *lookup = FindLookup( handle ) )
	{
		Assert( lookup->locked );
		lookup->edit[ColorIndex( color )] = value;
	}
}

color24 CColorCorrectionSystem::GetLookup( RGBX5551_t color )
{
	if ( !FindLookup( m_State->m_Unnamed ) )
		AddLookup( "unnamed" );
	return GetLookup( m_State->m_Unnamed, color );
}

color24 CColorCorrectionSystem::GetLookup( ColorCorrectionHandle_t handle, RGBX5551_t color )
{
	if ( handle == kDefault )
		return ConvertToColor24( color );
	const auto *lookup = FindLookup( handle );
	return lookup ? lookup->edit[ColorIndex( color )] : color24{};
}

void CColorCorrectionSystem::LoadLookup( const char *name )
{
	LoadLookup( m_State->m_Unnamed, name );
}

void CColorCorrectionSystem::LoadLookup( ColorCorrectionHandle_t handle, const char *name )
{
	auto *lookup = FindLookup( handle );
	if ( !lookup )
		return;
	Assert( lookup->locked );
	CUtlBuffer raw;
	if ( g_pFullFileSystem->ReadFile( name, "GAME", raw ) && raw.TellMaxPut() == sizeof( lookup->edit ) )
		memcpy( lookup->edit, raw.Base(), sizeof( lookup->edit ) );
	else if ( !lookup->warned )
	{
		Warning( "Color correction \"%s\": expected a 32x32x32 RGB lookup\n", name );
		lookup->warned = true;
	}
}

void CColorCorrectionSystem::CopyLookup( const color24 *colors )
{
	CopyLookup( m_State->m_Unnamed, colors );
}

void CColorCorrectionSystem::CopyLookup( ColorCorrectionHandle_t handle, const color24 *colors )
{
	if ( auto *lookup = FindLookup( handle ) )
	{
		Assert( lookup->locked );
		memcpy( lookup->edit, colors, sizeof( lookup->edit ) );
	}
}

void CColorCorrectionSystem::ResetLookup()
{
	ResetLookup( m_State->m_Unnamed );
}

void CColorCorrectionSystem::ResetLookup( ColorCorrectionHandle_t handle )
{
	if ( auto *lookup = FindLookup( handle ) )
	{
		Assert( lookup->locked );
		for ( int i = 0; i < kColors; ++i )
		{
			RGBX5551_t color{};
			color.r = i & 31;
			color.g = ( i >> 5 ) & 31;
			color.b = i >> 10;
			lookup->edit[i] = ConvertToColor24( color );
		}
	}
}

void CColorCorrectionSystem::ReleaseTextures()
{
	MaterialTransaction transaction;
	for ( auto *lookup : s_Lookups )
		ReleaseTextureStorage( TextureAccess::Data( *lookup->texture ) );
}

void CColorCorrectionSystem::RestoreTextures()
{
	MaterialTransaction transaction;
	for ( auto *lookup : s_Lookups )
		if ( TextureAccess::Data( *lookup->texture ).m_Handles.IsEmpty() )
			DownloadTextureNow( *lookup->texture, nullptr, 0 );
}

void CColorCorrectionSystem::ResetLookupWeights()
{
	const auto reset = [&]( int bank )
	{
		m_State->m_DefaultWeight[bank] = 0.0f;
		for ( auto *lookup : s_Lookups )
			lookup->weights[bank] = lookup->resettable[bank] ? 0.0f : 1.0f;
		s_Dirty[bank] = true;
	};
	if ( !IsImmediate() )
	{
		reset( kProducer );
		AppendPacket( ProducerFrame(), PacketTag::ResetColorCorrectionWeights, 0 );
	}
	else
	{
		reset( kReplay );
		if ( !s_ReplayingPacket && ThreadInMainThread() )
			reset( kProducer );
	}
}

int CColorCorrectionSystem::GetNumLookups()
{
	return ActiveCount( ReadBank() );
}

color24 CColorCorrectionSystem::ConvertToColor24( RGBX5551_t color )
{
	const auto expand = []( int value )
	{
		return static_cast<byte>( ( value << 3 ) | ( value >> 2 ) );
	};
	return { expand( color.r ), expand( color.g ), expand( color.b ) };
}

void CColorCorrectionSystem::SetResetable( ColorCorrectionHandle_t handle, bool resettable )
{
	auto *lookup = FindLookup( handle );
	if ( !lookup )
		return;
	if ( !IsImmediate() )
	{
		lookup->resettable[kProducer] = resettable;
		Queue( PacketTag::ColorCorrectionResettable, packet::LookupResettable{ handle, resettable } );
	}
	else
	{
		lookup->resettable[kReplay] = resettable;
		if ( !s_ReplayingPacket && ThreadInMainThread() )
			lookup->resettable[kProducer] = resettable;
	}
}

void CColorCorrectionSystem::EnableColorCorrection( bool enabled )
{
	if ( !IsImmediate() )
	{
		m_State->m_Enabled[kProducer] = enabled;
		Queue( PacketTag::ColorCorrectionEnable, packet::Bool{ enabled } );
	}
	else
	{
		m_State->m_Enabled[kReplay] = enabled;
		if ( !s_ReplayingPacket && ThreadInMainThread() )
			m_State->m_Enabled[kProducer] = enabled;
	}
}

void CColorCorrectionSystem::GetCurrentColorCorrection( ShaderColorCorrectionInfo_t *info )
{
	const int bank = ReadBank();
	const auto &order = OrderedLookups( bank );
	*info = {};
	info->m_nLookupCount = ActiveCount( bank );
	info->m_bIsEnabled = m_State->m_Enabled[bank] &&
	    ( info->m_nLookupCount || m_State->m_DefaultWeight[bank] != 0.0f );
	float total = 0.0f;
	for ( int i = 0; i < info->m_nLookupCount; ++i )
	{
		info->m_pLookupWeights[i] = order[i]->weights[bank];
		total += info->m_pLookupWeights[i];
	}
	if ( total > 1.0f )
	{
		const float inv = 1.0f / total;
		for ( int i = 0; i < info->m_nLookupCount; ++i )
			info->m_pLookupWeights[i] *= inv;
	}
	else
		info->m_flDefaultWeight = 1.0f - total;
}

void ReplayColorCorrectionUpload( ColorCorrectionHandle_t handle, const void *colors )
{
	auto *lookup = FindLookup( handle );
	if ( !lookup )
		return;
	memcpy( lookup->regenerator->m_Colors, colors, sizeof( lookup->regenerator->m_Colors ) );
	DownloadTextureNow( *lookup->texture, nullptr, 0 );
}

void ReplayColorCorrectionPacket( const PacketHeader &header )
{
	auto &system = ColorCorrectionInterface();
	const void *payload = &header + 1;
	s_ReplayingPacket = true;
	switch ( header.tag )
	{
	case PacketTag::ColorCorrectionEnable:
		system.EnableColorCorrection( static_cast<const packet::Bool *>( payload )->value );
		break;
	case PacketTag::ColorCorrectionWeight:
	{
		const auto &p = *static_cast<const packet::LookupWeight *>( payload );
		system.SetLookupWeight( p.handle, p.weight );
		break;
	}
	case PacketTag::ResetColorCorrectionWeights:
		system.ResetLookupWeights();
		break;
	case PacketTag::ColorCorrectionResettable:
	{
		const auto &p = *static_cast<const packet::LookupResettable *>( payload );
		system.SetResetable( p.handle, p.resettable );
		break;
	}
	case PacketTag::ColorCorrectionUpload:
	{
		const auto &p = *static_cast<const packet::LookupUpload *>( payload );
		ReplayColorCorrectionUpload( p.handle, p.colors.data );
		break;
	}
	default:
		Assert( false );
		break;
	}
	s_ReplayingPacket = false;
}
} // namespace materialsystem_mod
