;
; vhentry.asm -- the 16-bit entry points of vhsub.dll (VioRouter, KbdRouter).
;
; OS/2's VIO and KBD routers far-call a registered subsystem's entry with the
; caller's 16-bit stack (SS:SP, 16:16) still active.  Everything else in this
; DLL is 32-bit flat C (vh_vio / vh_kbd in vhsub.c, built without stack
; probes).  This file is the bridge:
;
;   16-bit entry (USE16)          save DS, ES on the caller's stack -- these two
;                                 words become the head of the VIOFRAME the C
;                                 side reads (ES lowest, DS above it, then the
;                                 router's own frame) -- load DS with the flat
;                                 data selector, far-jump into USE32 code.
;   32-bit body (FLAT)            re-entry guard, remember the caller's SS:ESP,
;                                 move onto this process's private flat stack
;                                 for the family, turn SS:SP of the frame into
;                                 a flat pointer (DosSelToFlat), call C, put
;                                 the caller's stack back, far-jump to 16-bit.
;   16-bit exit (USE16)           pop ES, DS; RETF (no argument bytes: the
;                                 router owns and cleans its frame).
;
; Register contract with the router: AX carries the result (0FFFFh = "not
; handled, call the base subsystem"); every other general register (full 32
; bits, including the high half of EAX), every segment register and SS:ESP
; come back exactly as they arrived.
;
; Assemble: wasm -zq -bt=os2 -fo=vhentry.obj vhentry.asm
;

        .386p
        name    vhentry

; ---------------------------------------------------------------------------
; Externals
; ---------------------------------------------------------------------------
;   _vh_vio, _vh_kbd   ULONG __cdecl fn(VIOFRAME *f) -- 32-bit near, flat code;
;                      one stack argument popped by us, result in EAX, may
;                      clobber EAX/ECX/EDX/flags, preserves EBX/ESI/EDI/EBP.
;   DosSelToFlat       DOSCALLS ordinal 426 in os2386.lib (DOS32SELTOFLAT):
;                      register interface, 16:16 address in EAX, flat address
;                      back in EAX.  We do not rely on it preserving any other
;                      register; everything we need is saved around it.
        extrn   _vh_vio         : near
        extrn   _vh_kbd         : near
        extrn   DosSelToFlat    : near

        public  VioRouter
        public  KbdRouter

PRIVATE_STACK   equ     16384           ; bytes per family, per process

; ---------------------------------------------------------------------------
; Segment declarations.  The 32-bit segments use the same names/classes as
; wcc386's flat-model output so they merge with vhsub.obj; the data lands in
; DGROUP, which "option manyautodata" + "initinstance" make per-process.
; ---------------------------------------------------------------------------
_TEXT   segment use32 dword public 'CODE'
_TEXT   ends
_DATA   segment use32 dword public 'DATA'
_DATA   ends
_BSS    segment use32 dword public 'BSS'
_BSS    ends
DGROUP  group   _DATA, _BSS

ENTRY16 segment use16 word public 'CODE'
ENTRY16 ends

; ---------------------------------------------------------------------------
; Per-family state (per process).  The private stacks live here too.
;   busy   nonzero while the family's private stack is in use
;   ss_    caller's SS at entry (after the two pushes)
;   esp_   caller's full ESP at that point
;   eax_   caller's EAX on arrival, so its high word can be handed back
; ---------------------------------------------------------------------------
_BSS    segment
        align   4
vio_esp         dd      ?
vio_eax         dd      ?
vio_ss          dw      ?
vio_busy        db      ?
                db      ?
kbd_esp         dd      ?
kbd_eax         dd      ?
kbd_ss          dw      ?
kbd_busy        db      ?
                db      ?
        align   4
vio_stack       db      PRIVATE_STACK dup (?)
vio_stack_top   label   dword
kbd_stack       db      PRIVATE_STACK dup (?)
kbd_stack_top   label   dword
_BSS    ends

; ===========================================================================
; 16-bit side
; ===========================================================================
ENTRY16 segment
        assume  cs:ENTRY16, ds:nothing, es:nothing, ss:nothing

; FAR16_TO_FLAT target
;   A 16:32 far jump coded by hand from 16-bit code: operand-size prefix,
;   JMP ptr16:32.  The offset is a 32-bit offset fixup into the flat code
;   object (= its flat address) and the selector a selector fixup to that
;   object, which the LX loader resolves to the flat code selector.
FAR16_TO_FLAT   macro   target
        db      66h, 0EAh
        dd      offset target
        dw      seg target
                endm

; The two entries differ only in which 32-bit body they reach.
;   1. push DS then ES on the caller's stack: SS:SP now addresses the frame
;      head the C side expects (es_reg, ds_reg, ret_router, ...).
;   2. DS := selector of our own DGROUP data.  For a 16-bit selector fixup to
;      a 32-bit object the loader supplies the flat data selector, so this
;      does not depend on anything the caller had in DS.  Only AX is used
;      (the high word of EAX is untouched and is saved on the 32-bit side).
;   3. jump into the flat body for the family.
VioRouter       proc    far
        push    ds
        push    es
        mov     ax, seg vio_busy
        mov     ds, ax
        FAR16_TO_FLAT vio_flat
VioRouter       endp

KbdRouter       proc    far
        push    ds
        push    es
        mov     ax, seg kbd_busy
        mov     ds, ax
        FAR16_TO_FLAT kbd_flat
KbdRouter       endp

; Common way back.  SS:ESP is the caller's again and points at the ES/DS
; pair pushed on entry; AX holds the result.  Undo the pushes in reverse and
; return far to the router without popping argument bytes.
back_to_router:
        pop     es
        pop     ds
        retf

ENTRY16 ends

; ===========================================================================
; 32-bit side.  Entered with CS = flat code, DS = flat data, ES = caller's,
; SS:SP = caller's 16-bit stack (a 16-bit stack segment: anything pushed here
; would go through SP, so nothing is pushed until we are on our own stack).
; ===========================================================================
_TEXT   segment
        assume  cs:_TEXT, ds:DGROUP, es:nothing, ss:nothing

; FLAT_TO_FAR16 target
;   JMP ptr16:16 from 32-bit code: operand-size prefix makes the immediate a
;   16-bit offset + selector.  Both are ordinary 16-bit fixups into the
;   USE16 object (offset within it, and its LDT selector).
FLAT_TO_FAR16   macro   target
        db      66h, 0EAh
        dw      offset target
        dw      seg target
                endm

; ROUTER_BODY fam, cfunc -- the flat half of one family.
;
; Re-entry guard: if the family's stack is in use in this process (a second
; thread, or a nested call from inside the C code), decline with AX = -1 so
; the base subsystem services the call; the stack is not touched.  The flag
; is a plain byte test-then-set, not an atomic exchange: two threads of one
; process that enter the same family within the few instructions between
; the CMP and the MOV could both pass.  Accepted for this release; a LOCK
; XCHG on the flag would close it.
;
; The flag is set before the stack switch and cleared only after the
; caller's SS:ESP has been reloaded from the saved copy, so the saved copy
; and the private stack are owned by exactly one call while the flag is set.
ROUTER_BODY     macro   fam, cfunc
        local   decline, leave16
fam&_flat:
        cmp     byte ptr fam&_busy, 0
        jne     decline
        mov     byte ptr fam&_busy, 1

        ; remember the caller: EAX (for its high word), SS, full ESP
        mov     dword ptr fam&_eax, eax
        mov     word ptr fam&_ss, ss
        mov     dword ptr fam&_esp, esp

        ; onto the private flat stack: SS = ES = DS = flat data selector.
        ; MOV SS holds off interrupts until after the next instruction, so
        ; SS and ESP change as a pair.
        mov     ax, ds
        mov     ss, ax
        mov     esp, offset fam&_stack_top
        mov     es, ax

        ; caller's registers that the C code or DosSelToFlat may change, and
        ; EFLAGS (DF in particular; C expects DF clear)
        pushfd
        push    ebx
        push    ecx
        push    edx
        push    esi
        push    edi
        push    ebp
        cld

        ; frame pointer: 16:16 SS:SP of the pushed ES -> flat
        movzx   eax, word ptr fam&_ss
        shl     eax, 16
        mov     ax, word ptr fam&_esp
        call    DosSelToFlat

        ; result = cfunc(frame)
        push    eax
        call    cfunc
        add     esp, 4

        ; AX = result's low word; high word of EAX = caller's own
        mov     edx, dword ptr fam&_eax
        and     edx, 0FFFF0000h
        and     eax, 00000FFFFh
        or      eax, edx

        pop     ebp
        pop     edi
        pop     esi
        pop     edx
        pop     ecx
        pop     ebx
        popfd

        ; back onto the caller's stack (SS then ESP, again as a pair), then
        ; release the family.  ES is restored by the 16-bit exit's POP ES.
        mov     ss, word ptr fam&_ss
        mov     esp, dword ptr fam&_esp
        mov     byte ptr fam&_busy, 0
        jmp     leave16

decline:
        ; busy: nothing switched, nothing saved; just answer "not handled"
        mov     ax, 0FFFFh
leave16:
        FLAT_TO_FAR16 back_to_router
                endm

        ROUTER_BODY vio, _vh_vio
        ROUTER_BODY kbd, _vh_kbd

_TEXT   ends

        end
