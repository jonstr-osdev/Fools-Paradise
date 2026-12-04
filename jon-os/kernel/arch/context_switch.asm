;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;;
;;; JON-STR 03-09-2026
;;;     - Cooperative context switch (x86-64)
;;;     - Saves/restores callee-saved regs + RSP
;;;     - Saves/restores FPU/SSE state via FXSAVE/FXRSTOR
;;;     - Task trampoline for newly created tasks
;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

[BITS 64]

extern task_exit

%define TASK_RSP_OFF		0
%define TASK_FXSAVE_OFF		16


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; context_switch(task_t *old_task, task_t *new_task)
;;;   rdi = old_task pointer
;;;   rsi = new_task pointer
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

global context_switch
context_switch:
	; save RFLAGS + callee-saved registers on current stack
	pushfq
	push	rbx
	push	rbp
	push	r12
	push	r13
	push	r14
	push	r15

	; save current RSP
	mov	[rdi + TASK_RSP_OFF], rsp

	; save old task's FPU/SSE state
	fxsave	[rdi + TASK_FXSAVE_OFF]

	; restore new task's FPU/SSE state
	fxrstor	[rsi + TASK_FXSAVE_OFF]

	; load new task's RSP
	mov	rsp, [rsi + TASK_RSP_OFF]

	; restore callee-saved registers + RFLAGS from new stack
	pop	r15
	pop	r14
	pop	r13
	pop	r12
	pop	rbp
	pop	rbx
	popfq

	ret					; returns into new task's execution


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; task_trampoline
;;;   First code a new task executes after context_switch.
;;;   r12 = entry function pointer (set up by task_create)
;;;   Calls entry function, then task_exit() on return.
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

global task_trampoline
task_trampoline:
    call r12                            ; call the task's entry function
    call task_exit                      ; entry returned -- exit task
.hang:
    hlt
    jmp .hang                           ; safety net
