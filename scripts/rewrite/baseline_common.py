"""Shared launch and readback for the renderer baseline's owned game sessions."""

import hashlib
import json
import os
from pathlib import Path
import re
import sys

WORK = Path(os.environ.get('L4D2_WORK_ROOT', 'C:/l4d2_work'))
sys.path[:0] = [str(WORK / 'acceptance/compare'), str(WORK / 'acceptance')]
from in_place_runtime import LAUNCHER, MOD, pin
from smoke_mod_launcher import Smoke

SIZE = (1280, 720)
CONTROLS = {
	'engine_no_focus_sleep': 0, 'fps_max': 0, 'mat_vsync': 0, 'r_framegen': 0,
	'con_notifytime': 0, 'cl_showfps': 0, 'mat_queue_mode': -1,
	'r_upscaler': 5, 'r_upscaler_scale': 1, 'r_ssr': 1, 'r_volumetric': 1,
	'r_ssr_quality': 1, 'r_ssr_resolution': 1, 'r_gtao_resolution': 0.5,
	'r_gtao_slices': 2, 'r_gtao_steps': 3, 'r_gtao_denoise': 1,
	'r_pbr_lean_lighting': 0, 'r_pbr_light_passes': 1, 'r_pbr_leaf_lighting': 0,
	'r_csm_cascades': 2, 'r_shadowmap_viewmodel_self': 1, 'r_shadowmap_filter': 1,
	'r_shadowmap_filter_quality': 1, 'r_shadowmap_resolution': 1,
	'mat_postfx_bloom_quality': 2, 'mat_motion_blur_quality': 2, 'r_volumetric_quality': 0,
}
MODULES = {
	'client.dll', 'server.dll', 'shaderapidx12.dll', 'stdshader_dx12.dll',
	'materialsystem.dll', 'studiorender.dll', 'materialsystem_mod.dll', 'studiorender_mod.dll',
}


def save(path, value):
	path.write_text(json.dumps(value, indent=2) + '\n', encoding='utf-8')


def prepare(label):
	# gpurun owns the lock and deployment; Smoke journals local files it temporarily replaces.
	return Smoke(label, False, *SIZE)


def launch(game, extra, fps=0):
	game.launch(None, ['-noborder', '+fps_max', str(fps), *extra, '+echo', 'REWRITE_CONSOLE_READY'])
	game.r.wait_for('game window', lambda: game.r.windows('game'), 120, shot_every=30)
	game.wait_pattern(r'(?m)^REWRITE_CONSOLE_READY\s*$', 120)


def ask(game, command, pattern, timeout=30):
	mark = game.r.mark('game')
	game.send(command)
	game.wait_pattern(pattern, timeout, mark)
	return game.text()[mark:]


def set_cvars(game, controls):
	items = list(controls.items())
	for i in range(0, len(items), 6):
		game.send('; '.join(f'{name} {value}' for name, value in items[i:i + 6]))


def check_cvars(game, expected):
	items = list(expected.items())
	for i in range(0, len(items), 6):
		batch = items[i:i + 6]
		text = ask(game, '; '.join([*(name for name, _ in batch), 'echo REWRITE_CVARS_END']),
			'REWRITE_CVARS_END')
		for name, value in batch:
			match = re.search(rf'(?i)"{re.escape(name)}" = "([^"]+)"', text)
			if not match or float(match[1]) != value:
				actual = match[1] if match else 'missing'
				raise RuntimeError(f'{name}: expected {value}, read {actual}')


def identity(game):
	modules = [Path(name) for name in game.r.modules('game')]
	return [pin(path) for path in [LAUNCHER, *(path for path in modules if path.name.lower() in MODULES)]]


def sha256(path):
	with path.open('rb') as source:
		return hashlib.file_digest(source, 'sha256').hexdigest()
