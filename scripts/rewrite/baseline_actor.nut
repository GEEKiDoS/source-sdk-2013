// Hold one native Witch at a fixed animation cycle with a non-neutral mouth flex.
RewriteWitch <- null;

function RewriteSpawnWitch()
{
	RewriteWitch = SpawnEntityFromTable( "witch", {
		origin = Vector( 307, 5634, 2656.03125 ), angles = "0 180 0"
	} );
	RewriteWitch.SetHealth( 800 );
	RewritePoseWitch( 0 );
	printl( "REWRITE_WITCH_READY " + RewriteWitch.GetModelName() );
}

function RewritePoseWitch( jaw )
{
	local actor = RewriteWitch;
	local sequence = actor.LookupSequence( "Idle_Standing" );
	if ( sequence < 0 )
		throw "Witch Idle_Standing sequence missing";
	actor.SetSequence( sequence );
	NetProps.SetPropFloat( actor, "m_flCycle", 0.25 );
	NetProps.SetPropFloat( actor, "m_flPlaybackRate", 0.0 );
	// Index 29 is jaw_drop on models/infected/witch.mdl.
	NetProps.SetPropFloatArray( actor, "m_flexWeight", jaw, 29 );
	printl( "REWRITE_WITCH_STATE " + actor.GetHealth() + " " + actor.GetOrigin() + " " + actor.GetAngles() );
	printl( "REWRITE_WITCH_JAW " + NetProps.GetPropFloatArray( actor, "m_flexWeight", 29 ) );
}
