// Recording-owner submission of studio shadow casters.
#include "shaderapi_dx12.h"

namespace shaderapidx12
{
bool CShaderAPIDX12::SubmitCaster( const CStudioCasterStrip &, const matrix3x4_t *, int )
{
	AssertMsg( false, "Studio caster submission is not implemented" );
	return false;
}
} // namespace shaderapidx12
