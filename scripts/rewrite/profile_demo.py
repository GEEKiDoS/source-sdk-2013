"""Replay the pinned demo tick window and record DX12 GPU and per-thread CPU milliseconds per Present."""

import argparse
from collections import Counter
import ctypes
from ctypes import wintypes
import os
from pathlib import Path
import re
import struct
import time

import psutil

from baseline_common import CONTROLS, MOD, SIZE, ask, check_cvars, identity, launch, prepare, save, set_cvars, sha256

DEMO_PATH = Path('C:/Users/Administrator/Downloads/test_3_2.dem')
DEMO = 'c0f4a72feca7a2a32a832d32548fb6f9754f6980fefc6cd1524a459ebb27c2b1'
TICKS = (15004, 15543)  # Correspond to server ticks 14888 and 15427.
# Byte offsets immediately after the two packets in the SHA-256-pinned protocol-3 recording.
PACKET_ENDS = (2575057, 2661334)
MARKERS = ('REWRITE_DEMO_START', 'REWRITE_DEMO_END')
STATS_FRAMES = 30
GPU_TIME = re.compile(rb'ShaderAPIDX12 GPU frame time: ([.\d]+) ms \((\d+) frames\)')
ALLOC_COUNTS = re.compile(
	rb'ShaderAPIDX12 render alloc/frame: min (\d+) avg [.\d]+ max (\d+) total (\d+) \((\d+) frames\) tid (\d+)'
)
USER32 = ctypes.WinDLL('user32')
USER32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
USER32.GetWindowThreadProcessId.restype = wintypes.DWORD


def thread_times(process):
	return {t.id: t.user_time + t.system_time for t in process.threads()}


def elapsed(before, after):
	return {tid: after[tid] - total for tid, total in before.items() if tid in after}


def marked_demo(data, *, final_command='demo_pause'):
	# dem_consolecmd: command byte, demo tick, byte length, NUL-terminated text.
	start, end = PACKET_ENDS
	def marker(tick, name, command):
		text = f'{command}; echo {name}\0'.encode('ascii')
		return struct.pack('<Bii', 4, tick, len(text)) + text
	return (data[:start] + marker(TICKS[0], MARKERS[0], 'demo_pause') + data[start:end]
		+ marker(TICKS[1], MARKERS[1], final_command) + data[end:])


def watch_window(game, process):
	# Tail until the embedded command pauses playback at the last packet of the window.
	with (MOD / 'console.log').open('rb') as log:
		log.seek(0, os.SEEK_END)
		before = thread_times(process) if process else {}
		start = time.perf_counter_ns()
		game.send('demo_resume')
		lines = bytearray()
		end_marker = MARKERS[1].encode()
		deadline = time.monotonic() + 25
		check = time.monotonic()
		while end_marker not in lines:
			lines.extend(log.read())
			now = time.monotonic()
			if now >= deadline:
				game.r.shot('demo_window_timeout')
				raise TimeoutError('demo did not confirm the end tick')
			if now >= check:
				game.r.check_alive()
				check = now + 0.5
			if end_marker not in lines:
				time.sleep(0.005)
		stop = time.perf_counter_ns()
		after = thread_times(process) if process else {}
	(game.out / 'window.log').write_bytes(lines)
	return start, stop, elapsed(before, after), lines


def render_thread(game, process, main_tid, busy):
	# Select the busiest measured worker that actually loses its work when queueing is disabled.
	# A transient worker can outrank it during a heavy clip and be idle already at the end marker.
	before = thread_times(process)
	game.settle(2)
	queued = elapsed(before, thread_times(process))
	set_cvars(game, {'mat_queue_mode': 0})
	check_cvars(game, {'mat_queue_mode': 0})
	game.settle(2)
	before = thread_times(process)
	game.settle(2)
	immediate = elapsed(before, thread_times(process))
	candidates = [tid for tid, seconds in queued.items() if tid != main_tid and tid in busy
		and seconds >= 0.25 and immediate.get(tid, 0) < seconds * 0.25]
	if not candidates:
		raise RuntimeError(f'material queue worker not identified: {queued=} {immediate=}')
	render_tid = max(candidates, key=busy.__getitem__)
	return render_tid, {'queued_cpu_seconds': queued[render_tid], 'immediate_cpu_seconds': immediate.get(render_tid, 0)}


def measure(label, config, extra, count_allocations, queue_mode=-1, *, warmup=True, gpu_only=False):
	digest = sha256(DEMO_PATH)
	if digest != DEMO:
		raise RuntimeError(f'wrong fixture: {DEMO_PATH} SHA-256 {digest}, expected {DEMO}')
	controls = {
		**CONTROLS, 'r_shadowmap_enable': int(config != 'off'),
		'r_shadowmap_max_realtime_lights': 4 if config == 'off' else int(config),
		'mat_queue_mode': queue_mode,
	}
	game = prepare(label)
	present = game.out / 'present-qpc.bin'
	os.environ['SOURCE_DX12_PRESENT_TRACE'] = str(present)
	try:
		fixture = game.out / 'rewrite_window.dem'
		fixture.write_bytes(marked_demo(DEMO_PATH.read_bytes()))
		game.files.install(fixture, MOD / fixture.name)
		launch(game, ['-dx12psotrace', '-dx12stats', '-dx12statsframes', str(STATS_FRAMES), *extra])
		set_cvars(game, controls)
		game.send('hideconsole; demo_timescale 1')
		ask(game, 'playdemo rewrite_window', 'DX12 level loading finished:', 60)
		game.settle(2)
		ask(game, 'demo_gototick 14980', rf'\b{MARKERS[0]}\b', 60)
		if count_allocations:
			debug_controls = {'sv_cheats': 1, 'mat_dx12_alloc_count': 1}
			set_cvars(game, debug_controls)
			controls.update(debug_controls)
		check_cvars(game, controls)
		game.settle(3)
		if warmup:
			# A paused view doesn't exercise the driver work triggered by the moving demo.
			ask(game, 'demo_resume', rf'\b{MARKERS[1]}\b')
			ask(game, 'demo_gototick 14980', rf'\b{MARKERS[0]}\b', 60)
			game.settle(3)
		process = None if gpu_only else psutil.Process(game.r.procs['game'].pid)
		main_tid = None if gpu_only else USER32.GetWindowThreadProcessId(game.r.windows('game')[0][0], None)
		start, stop, busy, stats = watch_window(game, process)
		ask(game, 'r_shadowmap_stats; echo REWRITE_STATS_END', r'\bREWRITE_STATS_END\b')
		allocations = None
		if count_allocations:
			blocks = [tuple(map(int, row)) for row in ALLOC_COUNTS.findall(stats)[1:-1]]
			owners = {tid for _, _, _, _, tid in blocks}
			if len(owners) != 1 or 0 in owners:
				raise RuntimeError('expected allocation samples from one recording thread across the timed window')
			worker = owners.pop()
			total = sum(requests for _, _, requests, _, _ in blocks)
			frames = sum(n for _, _, _, n, _ in blocks)
			allocations = {
				'min': min(low for low, _, _, _, _ in blocks), 'max': max(high for _, high, _, _, _ in blocks),
				'avg': total / frames, 'total': total, 'frames': frames, 'tid': worker,
			}
			ask(game, 'mat_dx12_alloc_stats', 'ShaderAPIDX12 render alloc report:')
			set_cvars(game, {'mat_dx12_alloc_count': 0})
			game.settle(1)
			ask(game, 'mat_dx12_alloc_stats', 'render allocation counting is inactive')
			calibration = {'source': 'dx12-recording-owner'}
		elif not gpu_only:
			worker, calibration = render_thread(game, process, main_tid, busy)
		binaries = identity(game)
		game.quit()
	finally:
		game.finish()
	presents = [ms for (ms,) in struct.iter_unpack('<d', present.read_bytes()) if start / 1e6 <= ms < stop / 1e6]
	if len(presents) < STATS_FRAMES * 3 or (not gpu_only and main_tid not in busy):
		raise RuntimeError('measurement is missing Present or main-thread samples')
	intervals = [b - a for a, b in zip(presents, presents[1:])]
	# Exclude edge blocks that can include paused frames or lag across the end boundary.
	gpu = [(float(ms), int(n)) for ms, n in GPU_TIME.findall(stats)[1:-1]]
	gpu_frames = sum(n for _, n in gpu)
	if not gpu_frames:
		raise RuntimeError('measurement is missing complete DX12 GPU timestamp blocks')
	n = len(presents)
	result = {
		'config': config, 'size': SIZE, 'demo_sha256': digest, 'demo_ticks': TICKS, 'launch_tail': extra,
		'warmup_replay': warmup,
		'qpc_start_ns': start, 'qpc_end_ns': stop, 'elapsed_seconds': (stop - start) / 1e9, 'presents': n,
		'frame_ms': sum(intervals) / len(intervals),
		'gpu_frames': gpu_frames, 'gpu_ms': sum(ms * count for ms, count in gpu) / gpu_frames,
		'render_allocations': allocations,
		'cvars': controls, 'binaries': binaries,
	}
	if not gpu_only:
		result.update(main_tid=main_tid, render_tid=worker, main_cpu_ms=busy[main_tid] * 1000 / n,
			render_cpu_ms=busy[worker] * 1000 / n, thread_cpu_seconds=dict(Counter(busy).most_common()),
			render_tid_check=calibration)
	save(game.out / 'profile.json', result)
	keys = ('config', 'presents', 'frame_ms', 'gpu_ms') if gpu_only else (
		'config', 'presents', 'main_cpu_ms', 'render_cpu_ms', 'frame_ms', 'gpu_ms')
	print({key: result[key] for key in keys})


def main():
	parser = argparse.ArgumentParser(description=__doc__)
	parser.add_argument('--alloc-count', action='store_true', help='count tier0 requests on the recording owner')
	parser.add_argument('--queue-mode', choices=(-1, 2), type=int, default=-1,
		help='material system queue mode for the measured window')
	parser.add_argument('--no-warmup', action='store_true', help='measure the first replay for startup diagnostics')
	parser.add_argument('label')
	parser.add_argument('config', choices=('4', '16', 'off'))
	parser.add_argument('launch_args', nargs=argparse.REMAINDER)
	args = parser.parse_args()
	extra = args.launch_args[1:] if args.launch_args[:1] == ['--'] else args.launch_args
	measure(args.label, args.config, extra, args.alloc_count, args.queue_mode, warmup=not args.no_warmup)


if __name__ == '__main__':
	main()
