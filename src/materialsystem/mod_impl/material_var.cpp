// Maintain SDK material-var caches and record parameter deltas.
#include "material_internal.h"

#include "mathlib/vmatrix.h"
#include "mod_core.h"
#include "mod_queue.h"
#include "shaderapi/ishaderapi.h"
#include "tier1/strtools.h"

#include <cmath>

namespace materialsystem_mod
{
namespace
{
// Symbols are interned at load. Each var retains the stable spelling for lock-free lookups.
CUtlSymbolTable s_Names( 0, 256, true );
thread_local bool s_ReplayActive = false;
const VMatrix kIdentity( 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 );

int FloatCacheInt( float value )
{
	const double wide = value;
	return wide >= INT_MIN && wide <= INT_MAX ? static_cast<int>( value ) : 0;
}

int ReadFloats( const char *text, float *values, int limit, char close )
{
	int count = 0;
	while ( count < limit )
	{
		char *end;
		const float value = strtof( text, &end );
		if ( text == end || !std::isfinite( value ) )
			break;
		values[count++] = value;
		text = end;
	}
	text += strspn( text, " \t\r\n" );
	return *text == close ? count : 0;
}

bool ReadMatrix( const char *text, VMatrix &matrix, bool matrix4x2 )
{
	text += strspn( text, " \t\r\n" );
	if ( *text == '[' )
	{
		float data[16];
		const int count = ReadFloats( text + 1, data, ARRAYSIZE( data ), ']' );
		if ( count == 16 )
		{
			memcpy( matrix.Base(), data, sizeof( data ) );
			return true;
		}
		if ( matrix4x2 && count == 8 )
		{
			matrix = kIdentity;
			memcpy( matrix.Base(), data, 8 * sizeof( float ) );
			return true;
		}
		return false;
	}

	float cx, cy, sx, sy, angle, x, y;
	if ( sscanf( text, "center %f %f scale %f %f rotate %f translate %f %f", &cx, &cy, &sx, &sy, &angle, &x, &y ) != 7 )
		return false;
	VMatrix transform;
	MatrixBuildTranslation( matrix, -cx, -cy, 0.0f );
	MatrixBuildScale( transform, sx, sy, 1.0f );
	MatrixMultiply( transform, matrix, matrix );
	MatrixBuildRotateZ( transform, angle );
	MatrixMultiply( transform, matrix, matrix );
	MatrixBuildTranslation( transform, cx + x, cy + y, 0.0f );
	MatrixMultiply( transform, matrix, matrix );
	return true;
}

int ReadVector( const char *text, float ( &values )[4] )
{
	text += strspn( text, " \t\r\n" );
	if ( *text != '[' && *text != '{' )
		return 0;
	const bool bytes = *text == '{';
	const int count = ReadFloats( text + 1, values, ARRAYSIZE( values ), bytes ? '}' : ']' );
	if ( bytes )
	{
		for ( int i = 0; i < count; ++i )
			values[i] *= 1.0f / 255.0f;
	}
	return count;
}

void FlushBeforeVarChange( IMaterial *material )
{
	IMatRenderContext *context = ImmediateContext();
	if ( g_pShaderAPI && context && BackingMaterial( context->GetCurrentMaterial() ) == material )
		g_pShaderAPI->FlushBufferedPrimitives();
}
} // namespace

struct CMaterialVar::State
{
	// Each bank owns these values. Only the replay bank writes the shared pass change ID.
	const char *name = nullptr;
	IMaterial *material;
	CMaterialVar *other = nullptr;
	uint32 *changeID = nullptr;
	int index = -1;
	bool replay = false, localCubemap = false;
	CUtlVector<char> string;
	VMatrix matrix;

	union
	{
		ITexture *texture;
		IMaterial *materialValue;
		void *fourCCValue;
	};

	FourCC fourCCType = FOURCC_UNKNOWN;

	explicit State( IMaterial *owner ) : material( owner ), texture( nullptr ) {}

	void ReleaseValue( MaterialVarType_t type )
	{
		if ( type == MATERIAL_VAR_TYPE_TEXTURE )
			ReleaseTexture( texture );
		else if ( type == MATERIAL_VAR_TYPE_MATERIAL )
			ReleaseMaterial( materialValue );
	}
};

CMaterialVar::CMaterialVar( IMaterial *material, const char *name ) : m_State( new State( material ) )
{
	m_Name = s_Names.AddString( name );
	m_State->name = s_Names.String( m_Name );
	m_pStringVal = nullptr;
	m_intVal = 0;
	m_VecVal.Init( 0, 0, 0, 0 );
	m_Type = MATERIAL_VAR_TYPE_UNDEFINED;
	m_nNumVectorComps = 0;
	m_bFakeMaterialVar = false;
	m_nTempIndex = 0xff;
}

CMaterialVar::~CMaterialVar()
{
	m_State->ReleaseValue( GetType() );
	delete m_State;
}

void CMaterialVarBank::Pair( CMaterialVar &producer, CMaterialVar &replay, int index, uint32 &changeID )
{
	Assert( !producer.m_State->other && !replay.m_State->other );
	replay.m_State->string.EnsureCapacity( producer.m_State->string.NumAllocated() );
	if ( replay.IsDefined() && replay.GetType() == MATERIAL_VAR_TYPE_STRING )
		replay.m_pStringVal = replay.m_State->string.Base();
	producer.m_State->other = &replay;
	producer.m_State->index = index;
	replay.m_State->other = &producer;
	replay.m_State->replay = true;
	replay.m_State->changeID = &changeID;
}

void CMaterialVarBank::Unpair( CMaterialVar &var )
{
	if ( CMaterialVar *other = var.m_State->other )
	{
		other->m_State->other = nullptr;
		var.m_State->other = nullptr;
	}
	var.m_State->index = -1;
	var.m_State->replay = false;
	var.m_State->changeID = nullptr;
}

bool CMaterialVarBank::InReplay()
{
	return s_ReplayActive;
}

void SetMaterialReplayActive( bool active )
{
	s_ReplayActive = active;
}

CMaterialVar &CMaterialVarBank::Current( CMaterialVar &var )
{
	const auto &state = *var.m_State;
	if ( state.other && state.replay != s_ReplayActive && ( s_ReplayActive || !IsRenderOwner() ) )
		return *state.other;
	return var;
}

const CMaterialVar &CMaterialVarBank::Current( const CMaterialVar &var )
{
	return Current( const_cast<CMaterialVar &>( var ) );
}

namespace
{
packet::MaterialVarDelta Delta( MaterialVarType_t type )
{
	packet::MaterialVarDelta delta{};
	delta.type = type;
	return delta;
}
} // namespace

packet::MaterialVarDelta CMaterialVarBank::Capture( const CMaterialVar &var )
{
	const auto &state = *var.m_State;
	auto delta = Delta( var.GetType() );
	delta.components = static_cast<uint8>( var.VectorSizeFast() );
	switch ( delta.type )
	{
	case MATERIAL_VAR_TYPE_FLOAT:
		delta.floats[0] = var.GetFloatValueFast();
		break;
	case MATERIAL_VAR_TYPE_INT:
		delta.integer = var.GetIntValueFast();
		break;
	case MATERIAL_VAR_TYPE_STRING:
		delta.bytes = { var.m_pStringVal, static_cast<size_t>( state.string.Count() ) };
		break;
	case MATERIAL_VAR_TYPE_VECTOR:
		memcpy( delta.floats, var.m_VecVal.Base(), sizeof( delta.floats ) );
		break;
	case MATERIAL_VAR_TYPE_MATRIX:
		delta.bytes = { state.matrix.Base(), sizeof( VMatrix ) };
		break;
	case MATERIAL_VAR_TYPE_TEXTURE:
		delta.texture = state.texture;
		delta.components = static_cast<uint8>( state.localCubemap );
		break;
	case MATERIAL_VAR_TYPE_MATERIAL:
		delta.materialValue = state.materialValue;
		break;
	case MATERIAL_VAR_TYPE_FOURCC:
		delta.fourCC = { state.fourCCType, state.fourCCValue };
		break;
	default:
		break;
	}
	return delta;
}

void SetMaterialVarLocalCubemap( IMaterialVar &var )
{
	auto delta = Delta( MATERIAL_VAR_TYPE_TEXTURE );
	delta.components = 1; // Texture delta with no owned texture: resolve against the context on access.
	CMaterialVarBank::Set( static_cast<CMaterialVar &>( var ), delta );
}

// Values in packet storage never become a bank's backing memory.
void CMaterialVarBank::Apply( CMaterialVar &var, const packet::MaterialVarDelta &delta )
{
	auto &state = *var.m_State;
	const auto oldType = var.GetType();
	const auto type = delta.type;
	if ( type == MATERIAL_VAR_TYPE_TEXTURE )
		RetainTexture( delta.texture );
	else if ( type == MATERIAL_VAR_TYPE_MATERIAL )
		RetainMaterial( delta.materialValue );
	state.ReleaseValue( oldType );

	var.m_Type = static_cast<uint8>( type );
	var.m_nNumVectorComps = type == MATERIAL_VAR_TYPE_TEXTURE ? 0 : delta.components;
	var.m_intVal = 0;
	var.m_VecVal.Init( 0, 0, 0, 0 );
	var.m_pStringVal = nullptr;
	switch ( type )
	{
	case MATERIAL_VAR_TYPE_STRING:
		state.string.SetCountNonDestructively( static_cast<int>( delta.bytes.size ) );
		memmove( state.string.Base(), delta.bytes.data, delta.bytes.size );
		var.m_pStringVal = state.string.Base();
		var.m_intVal = atoi( var.m_pStringVal );
		{
			const float val = strtof( var.m_pStringVal, nullptr );
			var.m_VecVal.Init( val, val, val, val );
		}
		break;
	case MATERIAL_VAR_TYPE_INT:
		var.m_intVal = delta.integer;
		{
			const float val = static_cast<float>( delta.integer );
			var.m_VecVal.Init( val, val, val, val );
		}
		break;
	case MATERIAL_VAR_TYPE_FLOAT:
	{
		const float val = delta.floats[0];
		var.m_VecVal.Init( val, val, val, val );
		var.m_intVal = FloatCacheInt( val );
	}
	break;
	case MATERIAL_VAR_TYPE_VECTOR:
		memcpy( var.m_VecVal.Base(), delta.floats, sizeof( delta.floats ) );
		var.m_intVal = FloatCacheInt( delta.floats[0] );
		break;
	case MATERIAL_VAR_TYPE_MATRIX:
		memcpy( state.matrix.Base(), delta.bytes.data, sizeof( VMatrix ) );
		break;
	case MATERIAL_VAR_TYPE_TEXTURE:
		state.texture = delta.texture;
		state.localCubemap = delta.components != 0;
		break;
	case MATERIAL_VAR_TYPE_MATERIAL:
		state.materialValue = delta.materialValue;
		break;
	case MATERIAL_VAR_TYPE_FOURCC:
		state.fourCCType = delta.fourCC.type;
		state.fourCCValue = delta.fourCC.value;
		break;
	default:
		break;
	}
	if ( state.changeID )
		++*state.changeID;
}

void CMaterialVarBank::Set( CMaterialVar &var, const packet::MaterialVarDelta &input )
{
	auto &target = Current( var );
	const auto &state = *target.m_State;
	if ( target.GetType() == input.type )
	{
		switch ( input.type )
		{
		case MATERIAL_VAR_TYPE_UNDEFINED:
			return;
		case MATERIAL_VAR_TYPE_FLOAT:
			if ( target.GetFloatValueFast() == input.floats[0] )
				return;
			break;
		case MATERIAL_VAR_TYPE_INT:
			if ( target.GetIntValueFast() == input.integer )
				return;
			break;
		case MATERIAL_VAR_TYPE_STRING:
			if ( !strcmp( target.m_pStringVal, static_cast<const char *>( input.bytes.data ) ) )
				return;
			break;
		case MATERIAL_VAR_TYPE_VECTOR:
			if ( target.VectorSizeFast() == input.components &&
			     !memcmp( target.m_VecVal.Base(), input.floats, sizeof( input.floats ) ) )
				return;
			break;
		case MATERIAL_VAR_TYPE_MATRIX:
			if ( !memcmp( state.matrix.Base(), input.bytes.data, sizeof( VMatrix ) ) )
				return;
			break;
		case MATERIAL_VAR_TYPE_TEXTURE:
			if ( state.texture == input.texture && state.localCubemap == ( input.components != 0 ) )
				return;
			break;
		case MATERIAL_VAR_TYPE_MATERIAL:
			if ( state.materialValue == input.materialValue )
				return;
			break;
		case MATERIAL_VAR_TYPE_FOURCC:
			if ( state.fourCCType == input.fourCC.type && state.fourCCValue == input.fourCC.value )
				return;
			break;
		default:
			break;
		}
	}

	// Unbounded strings can grow at an explicit mutation boundary, never while reapplying producer packets.
	const bool growReplay = state.other && !state.replay && input.type == MATERIAL_VAR_TYPE_STRING &&
	    input.bytes.size > static_cast<size_t>( state.string.NumAllocated() ) && !IsRenderOwner();
	if ( growReplay )
		BeginMaterialTransaction();
	Apply( target, input );
	if ( !state.other || state.replay )
		return;

	auto delta = input;
	// A caller can point into a var's current string/matrix. Use its new owned value after applying.
	if ( delta.type == MATERIAL_VAR_TYPE_STRING )
		delta.bytes.data = target.m_pStringVal;
	else if ( delta.type == MATERIAL_VAR_TYPE_MATRIX )
		delta.bytes.data = state.matrix.Base();

	if ( IsRenderOwner() )
	{
		FlushBeforeVarChange( state.material );
		Apply( *state.other, delta );
		if ( growReplay )
			EndMaterialTransaction();
		return;
	}

	CFrameSlot &slot = ProducerFrame();
	delta.material = state.material;
	delta.paramIndex = state.index;
	switch ( delta.type )
	{
	case MATERIAL_VAR_TYPE_STRING:
	case MATERIAL_VAR_TYPE_MATRIX:
		delta.bytes = CopyFrameBytes( slot, delta.bytes.data, delta.bytes.size, alignof( float ) );
		break;
	case MATERIAL_VAR_TYPE_TEXTURE:
		RetainPacketTexture( slot, delta.texture );
		break;
	case MATERIAL_VAR_TYPE_MATERIAL:
		RetainPacketMaterial( slot, delta.materialValue );
		break;
	// FourCC's opaque pointer borrows the SDK caller's payload lifetime; the ABI has no byte count.
	default:
		break;
	}
	RetainPacketMaterial( slot, delta.material );
	*static_cast<packet::MaterialVarDelta *>( AppendPacket( slot, PacketTag::MaterialVarDelta, sizeof( delta ) ) ) =
	    delta;
}

void ReplayMaterialVarDelta( const packet::MaterialVarDelta &delta )
{
	FlushBeforeVarChange( delta.material );
	auto **params = ReplayLocalMaterialParams( *delta.material );
	CMaterialVarBank::Apply( *static_cast<CMaterialVar *>( params[delta.paramIndex] ), delta );
}

ITexture *CMaterialVar::GetTextureValue()
{
	auto &var = CMaterialVarBank::Current( *this );
	if ( !var.IsTexture() )
		EnsureMaterialTextures( var.m_State->material );
	if ( var.IsTexture() )
	{
		if ( var.m_State->localCubemap )
		{
			IMatRenderContext *context = CMaterialVarBank::InReplay() ? ImmediateContext() : ThreadContext();
			if ( !context )
				context = ImmediateContext();
			if ( ITexture *texture = context ? context->GetLocalCubemap() : nullptr )
				return texture;
		}
		else if ( ITexture *texture = var.m_State->texture )
			return texture;
	}
	return &ErrorTexture();
}

const char *CMaterialVar::GetName() const
{
	return m_State->name;
}

MaterialVarSym_t CMaterialVar::GetNameAsSymbol() const
{
	return m_Name;
}

void CMaterialVar::SetFloatValue( float value )
{
	auto delta = Delta( MATERIAL_VAR_TYPE_FLOAT );
	delta.components = 1;
	delta.floats[0] = value;
	CMaterialVarBank::Set( *this, delta );
}

void CMaterialVar::SetIntValue( int value )
{
	auto delta = Delta( MATERIAL_VAR_TYPE_INT );
	delta.components = 1;
	delta.integer = value;
	CMaterialVarBank::Set( *this, delta );
}

void CMaterialVar::SetStringValue( const char *value )
{
	auto delta = Delta( MATERIAL_VAR_TYPE_STRING );
	value = value ? value : "";
	delta.bytes = { value, strlen( value ) + 1 };
	CMaterialVarBank::Set( *this, delta );
}

const char *CMaterialVar::GetStringValue() const
{
	const auto &var = CMaterialVarBank::Current( *this );
	thread_local char text[256];
	switch ( var.GetType() )
	{
	case MATERIAL_VAR_TYPE_STRING:
		return var.m_pStringVal;
	case MATERIAL_VAR_TYPE_INT:
		V_snprintf( text, sizeof( text ), "%d", var.m_intVal );
		return text;
	case MATERIAL_VAR_TYPE_FLOAT:
		V_snprintf( text, sizeof( text ), "%g", var.m_VecVal[0] );
		return text;
	case MATERIAL_VAR_TYPE_TEXTURE:
		return var.m_State->localCubemap ? "env_cubemap" :
		                                   ( var.m_State->texture ? var.m_State->texture->GetName() : "" );
	case MATERIAL_VAR_TYPE_MATERIAL:
		return var.m_State->materialValue ? var.m_State->materialValue->GetName() : "";
	case MATERIAL_VAR_TYPE_UNDEFINED:
		return "<UNDEFINED>";
	case MATERIAL_VAR_TYPE_VECTOR:
	case MATERIAL_VAR_TYPE_MATRIX:
	{
		const bool matrix = var.GetType() == MATERIAL_VAR_TYPE_MATRIX;
		const float *values = matrix ? var.m_State->matrix.Base() : var.m_VecVal.Base();
		const int count = matrix ? 16 : var.VectorSizeFast();
		int used = V_snprintf( text, sizeof( text ), "[" );
		for ( int i = 0; i < count; ++i )
			used += V_snprintf( text + used, sizeof( text ) - used, " %g", values[i] );
		V_snprintf( text + used, sizeof( text ) - used, " ]" );
		return text;
	}
	default:
		return "";
	}
}

void CMaterialVar::SetFourCCValue( FourCC type, void *data )
{
	auto delta = Delta( MATERIAL_VAR_TYPE_FOURCC );
	delta.fourCC = { type, data };
	CMaterialVarBank::Set( *this, delta );
}

void CMaterialVar::GetFourCCValue( FourCC *type, void **data )
{
	const auto &var = CMaterialVarBank::Current( *this );
	const bool defined = var.GetType() == MATERIAL_VAR_TYPE_FOURCC;
	*type = defined ? var.m_State->fourCCType : FOURCC_UNKNOWN;
	*data = defined ? var.m_State->fourCCValue : nullptr;
}

void CMaterialVar::SetVecValue( const float *value, int components )
{
	Assert( components > 0 && components <= 4 );
	if ( components <= 0 || components > 4 )
		return;
	auto delta = Delta( MATERIAL_VAR_TYPE_VECTOR );
	delta.components = static_cast<uint8>( components );
	memcpy( delta.floats, value, components * sizeof( float ) );
	CMaterialVarBank::Set( *this, delta );
}

void CMaterialVar::SetVecValue( float x, float y )
{
	const float value[] = { x, y };
	SetVecValue( value, ARRAYSIZE( value ) );
}

void CMaterialVar::SetVecValue( float x, float y, float z )
{
	const float value[] = { x, y, z };
	SetVecValue( value, ARRAYSIZE( value ) );
}

void CMaterialVar::SetVecValue( float x, float y, float z, float w )
{
	const float value[] = { x, y, z, w };
	SetVecValue( value, ARRAYSIZE( value ) );
}

void CMaterialVar::GetLinearVecValue( float *value, int components ) const
{
	Assert( components > 0 && components <= 4 );
	const float *data = GetVecValueInternal();
	for ( int i = 0; i < components; ++i )
		value[i] = GammaToLinear( data[i] );
}

void CMaterialVar::SetTextureValue( ITexture *texture )
{
	auto delta = Delta( MATERIAL_VAR_TYPE_TEXTURE );
	delta.texture = texture;
	CMaterialVarBank::Set( *this, delta );
}

IMaterial *CMaterialVar::GetMaterialValue()
{
	const auto &var = CMaterialVarBank::Current( *this );
	if ( var.GetType() != MATERIAL_VAR_TYPE_MATERIAL )
		EnsureMaterialTextures( var.m_State->material );
	return var.GetType() == MATERIAL_VAR_TYPE_MATERIAL ? var.m_State->materialValue : nullptr;
}

void CMaterialVar::SetMaterialValue( IMaterial *material )
{
	auto delta = Delta( MATERIAL_VAR_TYPE_MATERIAL );
	delta.materialValue = material;
	CMaterialVarBank::Set( *this, delta );
}

bool CMaterialVar::IsDefined() const
{
	return CMaterialVarBank::Current( *this ).GetType() != MATERIAL_VAR_TYPE_UNDEFINED;
}

void CMaterialVar::SetUndefined()
{
	CMaterialVarBank::Set( *this, Delta( MATERIAL_VAR_TYPE_UNDEFINED ) );
}

void CMaterialVar::SetMatrixValue( const VMatrix &matrix )
{
	auto delta = Delta( MATERIAL_VAR_TYPE_MATRIX );
	delta.bytes = { matrix.Base(), sizeof( VMatrix ) };
	CMaterialVarBank::Set( *this, delta );
}

const VMatrix &CMaterialVar::GetMatrixValue()
{
	const auto &var = CMaterialVarBank::Current( *this );
	return var.GetType() == MATERIAL_VAR_TYPE_MATRIX ? var.m_State->matrix : kIdentity;
}

bool CMaterialVar::MatrixIsIdentity() const
{
	const auto &var = CMaterialVarBank::Current( *this );
	return var.GetType() != MATERIAL_VAR_TYPE_MATRIX || var.m_State->matrix.IsIdentity();
}

void CMaterialVar::CopyFrom( IMaterialVar *src )
{
	const auto &source = CMaterialVarBank::Current( *static_cast<CMaterialVar *>( src ) );
	CMaterialVarBank::Set( *this, CMaterialVarBank::Capture( source ) );
}

void CMaterialVar::SetValueAutodetectType( const char *value )
{
	SetVmtVar( *this, value );
}

IMaterial *CMaterialVar::GetOwningMaterial()
{
	return m_State->material;
}

void CMaterialVar::SetVecComponentValue( float value, int component )
{
	Assert( component >= 0 && component < 4 );
	if ( component < 0 || component >= 4 )
		return;
	const auto &var = CMaterialVarBank::Current( *this );
	float data[4]{};
	const int count = var.VectorSizeFast();
	memcpy( data, var.m_VecVal.Base(), count * sizeof( float ) );
	data[component] = value;
	SetVecValue( data, MAX( count, component + 1 ) );
}

int CMaterialVar::GetIntValueInternal() const
{
	return CMaterialVarBank::Current( *this ).GetIntValueFast();
}

float CMaterialVar::GetFloatValueInternal() const
{
	return CMaterialVarBank::Current( *this ).GetFloatValueFast();
}

const float *CMaterialVar::GetVecValueInternal() const
{
	return CMaterialVarBank::Current( *this ).GetVecValueFast();
}

int CMaterialVar::VectorSizeInternal() const
{
	return CMaterialVarBank::Current( *this ).VectorSizeFast();
}

void CMaterialVar::GetVecValueInternal( float *value, int components ) const
{
	CMaterialVarBank::Current( *this ).GetVecValueFast( value, components );
}

static bool ReadInteger( const char *value, int &result )
{
	char *end;
	const long integer = strtol( value, &end, 10 );
	if ( end == value || end[strspn( end, " \t\r\n" )] )
		return false;
	result = static_cast<int>( integer );
	return true;
}

void SetVmtVar( IMaterialVar &var, const char *value, int type )
{
	switch ( type )
	{
	case SHADER_PARAM_TYPE_TEXTURE:
	case SHADER_PARAM_TYPE_ENVMAP:
	case SHADER_PARAM_TYPE_MATERIAL:
	case SHADER_PARAM_TYPE_STRING:
		var.SetStringValue( value );
		return;
	case SHADER_PARAM_TYPE_BOOL:
	case SHADER_PARAM_TYPE_INTEGER:
	{
		int integer;
		if ( !V_stricmp( value, "true" ) )
			var.SetIntValue( 1 );
		else if ( !V_stricmp( value, "false" ) )
			var.SetIntValue( 0 );
		else if ( ReadInteger( value, integer ) )
			var.SetIntValue( integer );
		else
			var.SetStringValue( value ); // InitShaderParams may consume an authored enum token.
		return;
	}
	case SHADER_PARAM_TYPE_FLOAT:
		var.SetFloatValue( strtof( value, nullptr ) );
		return;
	case SHADER_PARAM_TYPE_FOURCC:
		var.SetFourCCValue( FOURCC_UNKNOWN, nullptr );
		return;
	default:
		break;
	}

	VMatrix matrix;
	const bool matrixType = type == SHADER_PARAM_TYPE_MATRIX || type == SHADER_PARAM_TYPE_MATRIX4X2;
	if ( ( type < 0 || matrixType ) && ReadMatrix( value, matrix, type == SHADER_PARAM_TYPE_MATRIX4X2 ) )
	{
		var.SetMatrixValue( matrix );
		return;
	}
	if ( matrixType )
	{
		var.SetMatrixValue( kIdentity );
		return;
	}

	const int declaredComponents = type == SHADER_PARAM_TYPE_VEC2         ? 2 :
	    type == SHADER_PARAM_TYPE_VEC4                                    ? 4 :
	    type == SHADER_PARAM_TYPE_COLOR || type == SHADER_PARAM_TYPE_VEC3 ? 3 :
	                                                                        0;
	float data[4]{};
	const int count = ReadVector( value, data );
	if ( count )
	{
		var.SetVecValue( data, MAX( count, declaredComponents ) );
		return;
	}
	if ( declaredComponents )
	{
		const float scalar = strtof( value, nullptr );
		for ( int i = 0; i < declaredComponents; ++i )
			data[i] = scalar;
		var.SetVecValue( data, declaredComponents );
		return;
	}

	int integer;
	if ( ReadInteger( value, integer ) )
	{
		var.SetIntValue( integer );
		return;
	}
	char *end;
	const float scalar = strtof( value, &end );
	if ( end != value && std::isfinite( scalar ) && !end[strspn( end, " \t\r\n" )] )
		var.SetFloatValue( scalar );
	else
		var.SetStringValue( value );
}

void ClearMaterialVarSymbols()
{
	s_Names.RemoveAll();
}
} // namespace materialsystem_mod

MaterialVarSym_t IMaterialVar::GetSymbol( const char *name )
{
	return materialsystem_mod::s_Names.AddString( name );
}

MaterialVarSym_t IMaterialVar::FindSymbol( const char *name )
{
	return materialsystem_mod::s_Names.Find( name );
}

bool IMaterialVar::SymbolMatches( const char *name, MaterialVarSym_t symbol )
{
	return FindSymbol( name ) == symbol && symbol != UTL_INVAL_SYMBOL;
}

IMaterialVar *IMaterialVar::Create( IMaterial *material, const char *name )
{
	return new materialsystem_mod::CMaterialVar( material, name );
}

IMaterialVar *IMaterialVar::Create( IMaterial *material, const char *name, const VMatrix &value )
{
	IMaterialVar *var = Create( material, name );
	var->SetMatrixValue( value );
	return var;
}

IMaterialVar *IMaterialVar::Create( IMaterial *material, const char *name, const char *value )
{
	IMaterialVar *var = Create( material, name );
	var->SetStringValue( value );
	return var;
}

IMaterialVar *IMaterialVar::Create( IMaterial *material, const char *name, float *value, int components )
{
	IMaterialVar *var = Create( material, name );
	var->SetVecValue( value, components );
	return var;
}

IMaterialVar *IMaterialVar::Create( IMaterial *material, const char *name, float value )
{
	IMaterialVar *var = Create( material, name );
	var->SetFloatValue( value );
	return var;
}

IMaterialVar *IMaterialVar::Create( IMaterial *material, const char *name, int value )
{
	IMaterialVar *var = Create( material, name );
	var->SetIntValue( value );
	return var;
}

void IMaterialVar::Destroy( IMaterialVar *var )
{
	delete static_cast<materialsystem_mod::CMaterialVar *>( var );
}
