"""Capture the fixed campaign poses as lossless PNGs, or compare two captures in RGB8."""

import argparse
from pathlib import Path
import re
import uuid

import numpy as np
from PIL import Image

from baseline_common import CONTROLS, MOD, SIZE, ask, check_cvars, identity, launch, prepare, save, set_cvars

MAPS = {
	'c1m1_hotel': {
		'roof': ('653.46 5522.71 2852', '28.94 -106.03 0'),
		'hallway': ('227.1 5622.44 2656.03125', '3 0 0'),
		'viewmodel': ('2168 5630 2464.03125', '12 90 0'),
		'infected': ('232 5634 2656.03125', '2 0 0'),
	},
	'c1m2_streets': {
		'street': ('1960 3200 615', '8 -137 0'),
	},
	'c1m3_mall': {
		'glass': ('1650 -2900 280', '4 151 0'),
		'spotlight': ('850 -2150 280.03125', '-8 55 0'),
		'mall_floor': ('4500 -2800 0.03125', '8 180 0'),
	},
}
POSES = tuple(name for poses in MAPS.values() for name in poses)
# The logger can deliver getpos's two writes in either order.
XYZ = r'([-.\d]+ [-.\d]+ [-.\d]+)'
LOOK = re.compile(rf'(?s)(?=.*?\bsetpos {XYZ})(?=.*?\bsetang {XYZ})')
VISUAL = {
	'sv_cheats': 1,
	**CONTROLS, 'fps_max': 60, 'r_upscaler': 0, 'mat_antialias': 0, 'mat_motion_blur_quality': -1,
	'mat_force_tonemap_scale': 1, 'r_shadowmap_enable': 1, 'r_shadowmap_max_realtime_lights': 4,
	'sb_stop': 1, 'nb_stop': 1, 'cl_drawhud': 0, 'fov_desired': 90,
	'r_RainSimulate': 0, 'r_drawparticles': 0, 'cl_winddir': 0, 'cl_windspeed': 0,
	'sv_allow_wait_command': 1,
	'host_timescale': 1, 'host_framerate': 0, 'cl_savescreenshotstosteam': 0,
	'r_drawmodeldecals': 1,
}
ACTOR_CVARS = {'z_infected_decals': 1, 'flex_rules': 1, 'flex_smooth': 0}


def snap(game, label, *, submit=None):
	name = 'rewrite_' + uuid.uuid4().hex
	source = MOD / 'screenshots' / (name + '.tga')
	game.files.remember(source)
	(submit or game.send)('hideconsole; screenshot ' + name)

	def complete():
		try:
			with Image.open(source) as image:
				image.load()
				return image.size == SIZE
		except OSError:
			return False

	game.r.wait_for('complete engine TGA ' + label, complete, 20)
	with Image.open(source) as image:
		image.convert('RGB').save(game.out / (label + '.png'))


def position(game, pos, ang):
	game.send(f'setpos_exact {pos}')
	game.send(f'setang_exact {ang}')
	game.settle(2)
	match = LOOK.search(ask(game, 'getpos', LOOK.pattern))
	observed = f'setpos {match[1]};setang {match[2]}'
	coords = [tuple(map(float, field.split())) for field in match.groups()]
	want_pos, want_ang = (tuple(map(float, field.split())) for field in (pos, ang))
	if max(abs(a - b) for a, b in zip(coords[0], want_pos)) > 0.1:
		raise RuntimeError(f'pose translated: {observed}, wanted {pos}')
	if max(abs((a - b + 180) % 360 - 180) for a, b in zip(coords[1], want_ang)) > 0.1:
		raise RuntimeError(f'pose rotated: {observed}, wanted {ang}')
	return observed


def infected(game, pos, ang):
	# These client cvars are development-only in the console. The listen server shares their registry.
	for name, value in ACTOR_CVARS.items():
		game.send(f'script Convars.SetValue("{name}", {value})')
		ask(game, f'script printl("REWRITE_ACTOR_CVAR " + Convars.GetStr("{name}"))',
			rf'(?m)^REWRITE_ACTOR_CVAR {value}(?:\.0+)?\s*$')
	game.send('script_execute baseline_actor')
	ask(game, 'script RewriteSpawnWitch()', r'(?m)^REWRITE_WITCH_READY models/infected/witch\.mdl')
	game.send('r_drawviewmodel 1; give pistol; use weapon_pistol')
	position(game, pos, '13 0 0')
	game.send('+attack; wait 4; -attack')
	game.settle(2)
	report = ask(game, 'script RewritePoseWitch(0.85)', r'(?m)^REWRITE_WITCH_JAW 0\.85')
	health = int(re.search(r'(?m)^REWRITE_WITCH_STATE (\d+)', report)[1])
	if not 0 < health < 800:
		raise RuntimeError('fixture did not hit a live Witch: ' + report)
	game.send('r_drawviewmodel 0')
	return position(game, pos, ang)


def flashlight_off(game):
	player = 'GetListenServerHost()'
	effects = f'NetProps.GetPropInt({player}, "m_fEffects")'
	game.send(f'script NetProps.SetPropInt({player}, "m_fEffects", {effects} & ~4)')
	ask(game, f'script printl("REWRITE_FLASH " + ({effects} & 4))', r'(?m)^REWRITE_FLASH 0\s*$')


def capture(label, extra):
	game = prepare(label)
	rows = {}
	try:
		actor = Path(__file__).with_name('baseline_actor.nut')
		game.files.install(actor, MOD / 'scripts/vscripts' / actor.name)
		launch(game, ['-random_invariant', *extra], fps=60)
		game.send('sv_lan 1')
		for level, poses in MAPS.items():
			ask(game, f'map {level} coop', r'\[TAKEOVER\]: .* is looking for a bot to possess\.', 120)
			game.settle(2)
			set_cvars(game, VISUAL)
			if level == 'c1m1_hotel':
				# Its scripted intro otherwise owns the camera even after the player joins.
				game.send('ent_fire camera_intro_survivor_* Disable; ent_fire director ReleaseSurvivorPositions; '
					'ent_fire director FinishIntro')
			game.send('director_stop; ent_remove_all infected; ent_remove_all witch; hideconsole')
			game.settle(3)
			ask(game, 'noclip', r'(?i)noclip\s+ON')
			check_cvars(game, VISUAL)
			flashlight_off(game)
			for name, (pos, ang) in poses.items():
				game.send('r_drawviewmodel 0')
				if name == 'viewmodel':
					game.send('r_drawviewmodel 1; cl_viewmodelfovsurvivor 44; give rifle; use weapon_rifle')
				eye = infected(game, pos, ang) if name == 'infected' else position(game, pos, ang)
				snap(game, name)
				if name == 'infected':
					game.send('r_cleardecals')
					game.settle(1)
					snap(game, 'infected_no_decals')
					ask(game, 'script RewritePoseWitch(0)', r'(?m)^REWRITE_WITCH_JAW 0(?:\.0+)?\s*$')
					game.settle(1)
					snap(game, 'infected_neutral_jaw')
				rows[name] = {'map': level, 'setpos': pos, 'setang': ang, 'getpos': eye}
				save(game.out / 'poses.json', rows)
		save(game.out / 'manifest.json', {
			'launch_tail': extra, 'size': SIZE, 'cvars': VISUAL, 'actor_cvars': ACTOR_CVARS,
			'binaries': identity(game),
		})
		game.quit()
	finally:
		game.finish()


def compare(reference, candidate, poses=POSES):
	rows = {}
	for name in poses:
		with Image.open(reference / f'{name}.png') as left, Image.open(candidate / f'{name}.png') as right:
			if left.size != SIZE or right.size != SIZE or left.mode != 'RGB' or right.mode != 'RGB':
				raise ValueError(f'{name}: both images must be {SIZE} RGB')
			error = np.abs(np.asarray(left, dtype=np.int16) - np.asarray(right, dtype=np.int16))
			pixel = error.max(axis=2)
			rows[name] = {
				'max_abs': int(pixel.max()), 'mean_abs': float(error.mean()),
				'pct_pixels_gt_0': 100 * float(np.mean(pixel > 0)),
				'pct_pixels_gt_8': 100 * float(np.mean(pixel > 8)),
				'pct_pixels_gt_32': 100 * float(np.mean(pixel > 32)),
			}
	return rows


def main():
	parser = argparse.ArgumentParser(description=__doc__)
	sub = parser.add_subparsers(dest='command', required=True)
	run = sub.add_parser('capture')
	run.add_argument('label')
	run.add_argument('launch_args', nargs=argparse.REMAINDER)
	diff = sub.add_parser('compare')
	diff.add_argument('reference', type=Path)
	diff.add_argument('candidate', type=Path)
	diff.add_argument('output', type=Path)
	args = parser.parse_args()
	if args.command == 'capture':
		capture(args.label, args.launch_args[1:] if args.launch_args[:1] == ['--'] else args.launch_args)
	else:
		save(args.output, compare(args.reference, args.candidate))


if __name__ == '__main__':
	main()
