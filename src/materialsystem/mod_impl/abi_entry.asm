; One trampoline per patched slot. The original receives the same Windows x64 register/stack arguments
; and return address. The shared entry has unwind data; the tiny slot entries need no stack frame.
OPTION CASEMAP:NONE
EXTERN g_RendererAbiSlots:BYTE
EXTERN RendererAbi_Count:PROC
PUBLIC RendererAbi_Entries

.code
RendererAbi_Entry PROC FRAME
	sub rsp, 088h
	.allocstack 088h
	.endprolog
	mov [rsp + 020h], rcx
	mov [rsp + 028h], rdx
	mov [rsp + 030h], r8
	mov [rsp + 038h], r9
	movaps [rsp + 040h], xmm0
	movaps [rsp + 050h], xmm1
	movaps [rsp + 060h], xmm2
	movaps [rsp + 070h], xmm3
	mov [rsp + 080h], r10
	mov rcx, r10
	mov rdx, [rsp + 088h]
	call RendererAbi_Count
	mov rcx, [rsp + 020h]
	mov rdx, [rsp + 028h]
	mov r8, [rsp + 030h]
	mov r9, [rsp + 038h]
	movaps xmm0, [rsp + 040h]
	movaps xmm1, [rsp + 050h]
	movaps xmm2, [rsp + 060h]
	movaps xmm3, [rsp + 070h]
	mov r10, [rsp + 080h]
	add rsp, 088h
	jmp qword ptr [r10]
RendererAbi_Entry ENDP

ALIGN 16
RendererAbi_Entries LABEL BYTE
abiIndex = 0
REPT 4096
	ALIGN 16
	lea r10, g_RendererAbiSlots[abiIndex * 16]
	jmp RendererAbi_Entry
	abiIndex = abiIndex + 1
ENDM
END
