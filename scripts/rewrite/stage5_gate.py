"""Capture and time the owned DX12 effect path."""

import argparse
from hashlib import sha256
from pathlib import Path
import re

from baseline_common import MOD, ask, check_cvars, identity, launch, prepare, save, set_cvars
from capture_poses import MAPS, VISUAL, flashlight_off, position, snap
import profile_demo

LEVEL = 'c1m1_hotel'
POSES = ('roof', 'hallway', 'viewmodel', 'moving')
EFFECTS = {
	'r_gtao': 1, 'mat_postprocess_enable': 1, 'mat_postfx_dx12': 1,
	'mat_postfx_bloom_intensity': 300, 'mat_postfx_bloom_quality': 2,
	'mat_postfx_lensflare': 0.04, 'mat_postfx_awb': 0, 'mat_postfx_bodycam': 0,
	'r_motionvectors': 1, 'mat_motion_blur_quality': 2, 'mat_motion_blur_shutter_time': 0.016667,
}
DOF_CVARS = {'mat_dof_enabled': 1, 'mat_dof_override': 1}
COUNTERS = re.compile(r'ShaderAPIDX12 compute: (\d+) native dispatches, (\d+) arena growths')
GPU_EFFECT = re.compile(r'GPU event (.+): [\d.]+ ms/frame \(([\d.]+)/frame\)')
TILE_EVENTS = {'Motion blur tile reduce', 'Motion blur tile dilate'}


def timed_effects(text):
	return {name for name, count in GPU_EFFECT.findall(text) if float(count) > 0}


def check_dispatches(text):
	counts = [tuple(map(int, row)) for row in COUNTERS.findall(text)]
	if not any(dispatches for dispatches, _ in counts):
		raise RuntimeError('missing DX12 effect dispatch counters')
	if any(growth for _, growth in counts):
		raise RuntimeError(f'compute recording arena grew: {counts}')
	missing = {'GTAO compute', 'Bloom downsample', *TILE_EVENTS} - timed_effects(text)
	if missing:
		raise RuntimeError(f'missing GPU effect scopes: {sorted(missing)}')
	return counts


def moving_capture(game):
	controls = dict(EFFECTS, mat_motion_blur_enabled=1)

	def playback(command):
		# The pinned demo moves the camera on both sides of the end marker, unlike injected listen-server input.
		data = profile_demo.DEMO_PATH.read_bytes()
		digest = sha256(data).hexdigest()
		if digest != profile_demo.DEMO:
			raise RuntimeError(f'wrong demo fixture: {digest}')
		fixture = game.out / 'rewrite_motion.dem'
		fixture.write_bytes(profile_demo.marked_demo(data, final_command=f'{command}; wait 1; demo_pause'))
		game.files.install(fixture, MOD / fixture.name)
		ask(game, 'playdemo rewrite_motion', 'DX12 level loading finished:', 60)
		ask(game, 'demo_gototick 14980', rf'\b{profile_demo.MARKERS[0]}\b', 60)
		game.send('sv_cheats 1')
		set_cvars(game, controls)
		check_cvars(game, controls)
		# Leaving the listen server restores its VScript DOF override. The replay isolates motion blur.
		ask(game, 'mat_postfx_report_grade', r'(?m)^PostFX grade:[^\r\n]+ dof 0 transition ')
		ask(game, 'demo_resume', rf'\b{profile_demo.MARKERS[1]}\b')

	mark = game.r.mark('game')
	snap(game, 'moving', submit=playback)
	text = game.text()[mark:].split(profile_demo.MARKERS[0], 1)[1]
	if not TILE_EVENTS <= timed_effects(text):
		raise RuntimeError('missing motion tile GPU events in the moving replay')
	return dict(demo_sha256=profile_demo.DEMO, tick=profile_demo.TICKS[1], cvars=controls, dof=0)


def capture(label, mode, debug):
	# Film grain varies per frame and is unrelated to the effects under test.
	controls = dict(VISUAL, **EFFECTS, mat_motion_blur_static_skip=1, mat_grain_scale_override=0)
	controls['mat_queue_mode'] = mode
	if mode == 0:
		# Static poses match Stage 2's motion setting. The moving replay enables velocity tiles separately.
		controls['mat_motion_blur_quality'] = VISUAL['mat_motion_blur_quality']
	script_cvars = dict(DOF_CVARS, mat_motion_blur_enabled=int(mode != 0))
	extra = ['-random_invariant', '-dx12stats', '-dx12statsframes', '30', '+mat_queue_mode', str(mode),
		'+sv_lan', '1', *(['-dx12debug'] if debug else [])]
	game = prepare(label)
	clean_quit = False
	try:
		launch(game, extra, fps=60)
		binaries = identity(game)
		modules = {Path(row['path']).name.lower() for row in binaries}
		if not {'materialsystem_mod.dll', 'studiorender_mod.dll', 'shaderapidx12.dll', 'stdshader_dx12.dll'} <= modules:
			raise RuntimeError(f'incomplete owned deployment: {modules}')
		game.settle(3)
		ask(game, f'map {LEVEL} coop', r'\[TAKEOVER\]: .* is looking for a bot to possess\.', 120)
		game.settle(2)
		set_cvars(game, controls)
		game.send('ent_fire camera_intro_survivor_* Disable; ent_fire director ReleaseSurvivorPositions; '
			'ent_fire director FinishIntro; director_stop; ent_remove_all infected; ent_remove_all witch; hideconsole')
		game.settle(3)
		ask(game, 'noclip', r'(?i)noclip\s+ON')
		flashlight_off(game)
		check_cvars(game, controls)
		for name, value in script_cvars.items():
			# These dev-only cvars are writable through the listen server's shared registry.
			game.send(f'script Convars.SetValue("{name}", {value})')
			ask(game, f'script printl("BIND_CVAR {name} " + Convars.GetStr("{name}"))',
				rf'(?m)^BIND_CVAR {name} {value}(?:\.0+)?\s*$')
		ask(game, 'mat_postfx_report_grade', r'(?m)^PostFX grade:[^\r\n]+ dof 1 transition ')
		mark = game.r.mark('game')
		poses = {}
		for name in POSES[:-1]:
			game.send('r_drawviewmodel 1; cl_viewmodelfovsurvivor 44; give rifle; use weapon_rifle' if name == 'viewmodel'
				else 'r_drawviewmodel 0')
			poses[name] = position(game, *MAPS[LEVEL][name])
			game.settle(3)
			snap(game, name)
		game.settle(2)
		if mode == 0:
			poses['moving'] = moving_capture(game)
		text = game.text()[mark:]
		counts = check_dispatches(text)
		save(game.out / 'stage5.json', dict(mode=mode, debug=debug, poses=poses,
			cvars={**controls, **script_cvars}, binaries=binaries, dispatches=counts))
	finally:
		try:
			if (process := game.r.procs.get('game')) and process.poll() is None:
				game.quit()
				clean_quit = True
		finally:
			game.finish()
	if not clean_quit:
		raise RuntimeError('game exited before the quit check')
	if re.search(r'ShaderAPIDX12 debug layer (?:ERROR|CORRUPTION)|requested DX12 debug layer unavailable',
			(game.out / 'console.log').read_text(errors='replace')):
		raise RuntimeError('DX12 debug layer failed; see console.log')
	print('STAGE5_CAPTURE_PASS', label, game.out, flush=True)


def demo(label):
	profile_demo.CONTROLS.update(EFFECTS)
	profile_demo.measure(label, '4', [], False, gpu_only=True)

def main():
	parser = argparse.ArgumentParser(description=__doc__)
	commands = parser.add_subparsers(dest='command', required=True)
	run = commands.add_parser('capture')
	run.add_argument('label')
	run.add_argument('mode', type=int, choices=(0, 2, -1))
	run.add_argument('--debug', action='store_true')
	commands.add_parser('demo').add_argument('label')
	args = parser.parse_args()
	if args.command == 'capture':
		capture(args.label, args.mode, args.debug)
	else:
		demo(args.label)


if __name__ == '__main__':
	main()
