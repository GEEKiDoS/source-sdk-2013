"""Under gpurun, prove that a c1m1 DX12 window resumes rendering after Alt+Tab out and back."""

import argparse
import ctypes
from ctypes import wintypes
import os
import struct
import time
import tkinter as tk

from baseline_common import ask, check_cvars, identity, launch, prepare, save

USER32 = ctypes.WinDLL('user32', use_last_error=True)
KERNEL32 = ctypes.WinDLL('kernel32')
KERNEL32.GetCurrentThreadId.restype = wintypes.DWORD
USER32.AttachThreadInput.argtypes = [wintypes.DWORD, wintypes.DWORD, wintypes.BOOL]
USER32.AttachThreadInput.restype = wintypes.BOOL
USER32.GetAncestor.argtypes = [wintypes.HWND, wintypes.UINT]
USER32.GetAncestor.restype = wintypes.HWND
USER32.GetForegroundWindow.restype = wintypes.HWND
USER32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
USER32.GetWindowThreadProcessId.restype = wintypes.DWORD
USER32.SetForegroundWindow.argtypes = [wintypes.HWND]
USER32.SetForegroundWindow.restype = wintypes.BOOL
USER32.keybd_event.argtypes = [ctypes.c_ubyte, ctypes.c_ubyte, wintypes.DWORD, ctypes.c_size_t]

STOCK_DLLS = {
	'owned': (),
	'stock': ('materialsystem', 'studiorender'),
	'stockmat': ('materialsystem',),
	'stockstudio': ('studiorender',),
}


def key(vk, up=False):
	USER32.keybd_event(vk, 0, 2 if up else 0, 0)


def alt_tab():
	key(0x12)  # VK_MENU (Alt)
	try:
		key(0x09)
		key(0x09, up=True)
	finally:
		key(0x12, up=True)


def activate_window(hwnd):
	if USER32.SetForegroundWindow(hwnd):
		return
	# A background launch has no foreground permission. Borrow the current input queue only for activation.
	active = USER32.GetWindowThreadProcessId(USER32.GetForegroundWindow(), None)
	caller = KERNEL32.GetCurrentThreadId()
	if active == caller:
		active = USER32.GetWindowThreadProcessId(hwnd, None)
	if not USER32.AttachThreadInput(caller, active, True):
		raise ctypes.WinError(ctypes.get_last_error())
	try:
		USER32.SetForegroundWindow(hwnd)
	finally:
		USER32.AttachThreadInput(caller, active, False)


def verify(label, stack, mode):
	game = prepare(label)
	present = game.out / 'present-qpc.bin'
	os.environ['SOURCE_DX12_PRESENT_TRACE'] = str(present)
	stock = STOCK_DLLS[stack]
	flags = [f'-stock{base}' for base in stock]
	other = None
	try:
		launch(game, ['-dx12psotrace', '+mat_queue_mode', str(mode), *flags], fps=60)
		ask(game, 'sv_lan 1; map c1m1_hotel', r'SV_ActivateServer', 120)
		game.wait_pattern(r'(?m)^\[INTROS\] Team is frozen', 60)
		game.settle(28)
		check_cvars(game, {'mat_queue_mode': mode})
		ask(game, 'hideconsole; echo REWRITE_FOCUS_READY', r'(?m)^REWRITE_FOCUS_READY\s*$', 15)
		binaries = identity(game)
		names = {os.path.basename(binary['path']).lower() for binary in binaries}
		bases = ('materialsystem', 'studiorender')
		selected = {f'{base}{"" if base in stock else "_mod"}.dll' for base in bases}
		unselected = {f'{base}{"_mod" if base in stock else ""}.dll' for base in bases}
		if not (selected | {'shaderapidx12.dll'}) <= names or unselected & names:
			raise RuntimeError(f'unexpected renderer modules: {sorted(names)}')

		window = game.r.windows('game')[0][0]
		other = tk.Tk()
		other.title('Renderer focus witness')
		other.geometry('360x90+20+20')
		tk.Label(other, text='Alt+Tab focus witness').pack(expand=True)
		other.update()
		witness = USER32.GetAncestor(other.winfo_id(), 2)  # GA_ROOT (Tk's wrapper HWND)

		def focused(hwnd):
			other.update()
			return USER32.GetForegroundWindow() == hwnd

		activate_window(witness)
		game.r.wait_for(f'foreground witness HWND {witness:#x}', lambda: focused(witness), 5)
		activate_window(window)
		game.r.wait_for(f'foreground game HWND {window:#x}', lambda: focused(window), 5)
		game.jpeg('before')
		alt_tab()
		game.r.wait_for(f'Alt+Tab away to witness HWND {witness:#x}', lambda: focused(witness), 10)
		game.r.shot('away_desktop')
		game.settle(2)
		alt_tab()
		game.r.wait_for(f'Alt+Tab back to game HWND {window:#x}', lambda: focused(window), 10)
		returned = time.perf_counter_ns() / 1e6
		game.r.shot('returned_desktop')
		game.jpeg('returned')
		game.settle(1)
		if not focused(window):
			raise RuntimeError('game lost focus again before the capture finished')
		game.quit()
		trace = present.read_bytes()
		frames = sum(qpc >= returned for (qpc,) in struct.iter_unpack('<d', trace))
		if frames < 2:
			raise RuntimeError(f'only {frames} DXGI Presents after regaining focus')
		game.r.log(f'{frames} DXGI Presents after regaining focus')
		save(game.out / 'focus.json', {'stack': stack, 'queue_mode': mode, 'game_hwnd': window,
			'witness_hwnd': witness, 'returned_qpc_ms': returned, 'present_count_after_return': frames,
			'exit_code': 0, 'binaries': binaries})
	finally:
		if other is not None:
			other.destroy()
		game.finish()


if __name__ == '__main__':
	parser = argparse.ArgumentParser(description=__doc__)
	parser.add_argument('label')
	parser.add_argument('stack', choices=STOCK_DLLS)
	parser.add_argument('--queue-mode', type=int, choices=(-1, 0, 2), default=2)
	args = parser.parse_args()
	verify(args.label, args.stack, args.queue_mode)
