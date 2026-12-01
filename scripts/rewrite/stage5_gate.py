"""Capture and compare the native and legacy DX12 effect paths on the same deployment."""

import argparse
import json
import os
from hashlib import sha256
from pathlib import Path
import re

from baseline_common import MOD, ask, check_cvars, identity, launch, prepare, save, set_cvars
from capture_poses import MAPS, VISUAL, compare, flashlight_off, position, snap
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
COUNTERS = re.compile(r'ShaderAPIDX12 compute: (\d+) native dispatches, (\d+) arena growths, (\d+) legacy effect dispatches')
NATIVE_EFFECTS = re.compile(r'ShaderAPIDX12 native effects: GTAO=(\d+) PostFX=(\d+) motion tiles=(\d+)')



def load(path):
	return json.loads(path.read_text())


def matching(rows, fields):
	for field in fields:
		if any(row[field] != rows[0][field] for row in rows[1:]):
			raise RuntimeError(f'A/B controls differ: {field}')


def switches(arm):
	return ['-ownedmaterialsystem', *(['-legacydx12compute'] if arm == 'legacy' else [])]


def check_dispatches(text, arm):
	counts = [tuple(map(int, row)) for row in COUNTERS.findall(text)]
	if not counts:
		raise RuntimeError('missing DX12 effect dispatch counters')
	if any(growth or (native if arm == 'legacy' else legacy) for native, growth, legacy in counts):
		raise RuntimeError(f'{arm}: mixed effect paths or recording arena growth: {counts}')
	if arm == 'legacy' and not any(legacy for _, _, legacy in counts):
		raise RuntimeError('no legacy effect dispatches')
	if arm == 'native':
		effects = [tuple(map(int, row)) for row in NATIVE_EFFECTS.findall(text)]
		if not effects or not all(max(effect) for effect in zip(*effects)):
			raise RuntimeError(f'missing native GTAO, PostFX or motion tile dispatches: {effects}')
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
	tile_counts = re.findall(r'GPU event Motion blur tile reduce: [\d.]+ ms/frame \(([\d.]+)/frame\)', text)
	if not any(float(count) > 0 for count in tile_counts):
		raise RuntimeError('missing motion tile GPU events in the moving replay')
	return dict(demo_sha256=profile_demo.DEMO, tick=profile_demo.TICKS[1], cvars=controls, dof=0)


def capture(label, arm, mode, debug):
	# Film grain varies per frame; remove it from both image arms to isolate the requested effects.
	controls = dict(VISUAL, **EFFECTS, mat_motion_blur_static_skip=1, mat_grain_scale_override=0)
	controls['mat_queue_mode'] = mode
	if mode == 0:
		# Static poses match Stage 2's motion setting. The moving replay enables velocity tiles separately.
		controls['mat_motion_blur_quality'] = VISUAL['mat_motion_blur_quality']
	script_cvars = dict(DOF_CVARS, mat_motion_blur_enabled=int(mode != 0))
	extra = ['-random_invariant', '-dx12stats', '-dx12statsframes', '30', '+mat_queue_mode', str(mode),
		'+sv_lan', '1', *switches(arm), *(['-dx12debug'] if debug else [])]
	game = prepare(label)
	os.environ['L4D2_ABI_SURFACE_DIR'] = str(game.out)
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
		trace = (game.out / 'owned_device_init.log').read_text()
		modes = re.findall(r'render mode selected: (\w+)', trace)
		expected = 'immediate' if mode == 0 else 'queued'
		if (modes[-1] if modes else 'immediate') != expected:
			raise RuntimeError(f'mode {mode} did not select {expected}')
		if mode == 0:
			poses['moving'] = moving_capture(game)
		text = game.text()[mark:]
		counts = check_dispatches(text, arm)
		save(game.out / 'stage5.json', dict(arm=arm, mode=mode, debug=debug, poses=poses,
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


def demo(label, arm):
	profile_demo.CONTROLS.update(EFFECTS)
	profile_demo.measure(label, '4', switches(arm), False, gpu_only=True)


def timing_report(legacy, native, output):
	rows = [[load(path / 'profile.json') for path in arm] for arm in (legacy, native)]
	matching([*rows[0], *rows[1]], ('config', 'binaries', 'demo_sha256', 'demo_ticks', 'size', 'cvars', 'warmup_replay'))
	if not rows[0][0]['warmup_replay']:
		raise RuntimeError('the timings must come from a warmed replay')
	times = {}
	for arm, paths, profiles in zip(('legacy', 'native'), (legacy, native), rows):
		times[arm] = [row['gpu_ms'] for row in profiles]
		for path in paths:
			check_dispatches((path / 'window.log').read_text(errors='replace'), arm)
	legacy_avg, native_avg = (sum(samples) / len(samples) for samples in times.values())
	repeatability_ms = abs(times['legacy'][0] - times['legacy'][1])
	report = dict(samples_ms=times, legacy_avg_ms=legacy_avg, native_avg_ms=native_avg,
		change_pct=(native_avg / legacy_avg - 1) * 100, legacy_spread_ms=repeatability_ms,
		within_noise=native_avg <= legacy_avg + repeatability_ms)
	save(output, report)
	return report['within_noise']


def image_report(legacy, repeat, native, baseline, output):
	arms = [load(path / 'stage5.json') for path in (legacy, repeat, native)]
	matching(arms, ('binaries', 'mode', 'debug', 'cvars'))
	matching([row['poses'] for row in arms], ('moving',))
	if [row['arm'] for row in arms] != ['legacy', 'legacy', 'native']:
		raise RuntimeError('expected legacy repeat and native image lanes')
	floors = load(baseline)
	repeat_rows = compare(legacy, repeat, POSES)
	floors['moving'] = repeat_rows['moving']
	rows = compare(legacy, native, POSES)
	report = {name: dict(diff=row, floor=floors[name], legacy_repeat=repeat_rows[name],
		within_noise=all(value <= floors[name][metric] for metric, value in row.items()))
		for name, row in rows.items()}
	save(output, report)
	return all(row['within_noise'] for row in report.values())


def main():
	parser = argparse.ArgumentParser(description=__doc__)
	commands = parser.add_subparsers(dest='command', required=True)
	for name in ('capture', 'demo'):
		run = commands.add_parser(name)
		run.add_argument('label')
		run.add_argument('arm', choices=('legacy', 'native'))
		if name == 'capture':
			run.add_argument('mode', type=int, choices=(0, 2, -1))
			run.add_argument('--debug', action='store_true')
	images = commands.add_parser('compare')
	for path in ('legacy', 'repeat', 'native', 'baseline', 'output'):
		images.add_argument(path, type=Path)
	timing = commands.add_parser('timing')
	timing.add_argument('--legacy', type=Path, nargs=2, required=True)
	timing.add_argument('--native', type=Path, nargs=2, required=True)
	timing.add_argument('output', type=Path)
	args = parser.parse_args()
	if args.command == 'capture':
		capture(args.label, args.arm, args.mode, args.debug)
	elif args.command == 'demo':
		demo(args.label, args.arm)
	elif args.command == 'timing':
		raise SystemExit(not timing_report(args.legacy, args.native, args.output))
	else:
		raise SystemExit(not image_report(args.legacy, args.repeat, args.native, args.baseline, args.output))


if __name__ == '__main__':
	main()
