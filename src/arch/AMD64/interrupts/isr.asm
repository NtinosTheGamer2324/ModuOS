; isr.asm
;
; Hardware interrupt entry stubs.
;   IRQ_STUB n         - line n, vector 0x20+n, calls irq_dispatch(RDI = n)
;   MSI_STUB n         - MSI slot n, vector 0x90+n, calls msi_dispatch(RDI = n)
;   apic_timer_stub    - LAPIC timer vector, calls apic_timer_dispatch()
;   apic_resched_stub  - IPI vector, calls smp_resched_dispatch()
;   apic_error_stub    - LAPIC error vector, calls apic_error_dispatch()
;   apic_spurious_stub - LAPIC spurious vector; must not EOI, so it only irets

global irq_stubs
global msi_stubs
global apic_timer_stub
global apic_resched_stub
global apic_error_stub
global apic_spurious_stub
extern irq_dispatch
extern msi_dispatch
extern apic_timer_dispatch
extern smp_resched_dispatch
extern apic_error_dispatch
extern schedule
extern should_reschedule
extern check_sigkill_on_user_return

; C handlers can be interrupted at any point in kernel code, so the entry
; stack is not guaranteed to have the SysV call-site alignment.
%macro CALL_C_ALIGNED 1
    mov rbx, rsp
    and rsp, -16
    call %1
    mov rsp, rbx
%endmacro

; IRQ_BODY name, rdi_value, handler
;   name       - global label of the stub
;   rdi_value  - passed to the handler in RDI (ignored by handlers without args)
;   handler    - C function to call; returns nothing
%macro IRQ_BODY 3
global %1
%1:
    cld

    test word [rsp + 8], 3
    jz .from_kernel
    swapgs

.from_kernel:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    mov rdi, %2
    CALL_C_ALIGNED %3

    ; Only preempt when returning to userspace (CPL 3).
    ; The iretq frame is now at [rsp + 15*8]: RIP, CS, RFLAGS, RSP, SS.
    ; CS is at offset +8 from RIP, i.e. [rsp + 15*8 + 8].
    test word [rsp + 15*8 + 8], 3
    jz .no_preempt

    ; Returning to ring-3: check need_resched and invoke schedule() if set.
    ; Interrupts are still disabled here (we're in IRQ context), which is
    ; exactly the condition schedule() needs to do a safe context switch.
    CALL_C_ALIGNED should_reschedule
    test eax, eax
    jz .no_preempt
    CALL_C_ALIGNED schedule

.no_preempt:
    test word [rsp + 15*8 + 8], 3
    jz .no_sigkill_check
    ; User code may not make another syscall to observe a pending SIGKILL.
    CALL_C_ALIGNED check_sigkill_on_user_return

.no_sigkill_check:
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax

    test word [rsp + 8], 3
    jz .return_to_kernel
    swapgs

.return_to_kernel:
    iretq
%endmacro

%macro IRQ_STUB 1
IRQ_BODY irq_stub%1, %1, irq_dispatch
%endmacro

%macro MSI_STUB 1
IRQ_BODY msi_stub%1, %1, msi_dispatch
%endmacro

section .text

IRQ_STUB 0
IRQ_STUB 1
IRQ_STUB 2
IRQ_STUB 3
IRQ_STUB 4
IRQ_STUB 5
IRQ_STUB 6
IRQ_STUB 7
IRQ_STUB 8
IRQ_STUB 9
IRQ_STUB 10
IRQ_STUB 11
IRQ_STUB 12
IRQ_STUB 13
IRQ_STUB 14
IRQ_STUB 15
IRQ_STUB 16
IRQ_STUB 17
IRQ_STUB 18
IRQ_STUB 19
IRQ_STUB 20
IRQ_STUB 21
IRQ_STUB 22
IRQ_STUB 23
IRQ_STUB 24
IRQ_STUB 25
IRQ_STUB 26
IRQ_STUB 27
IRQ_STUB 28
IRQ_STUB 29
IRQ_STUB 30
IRQ_STUB 31
IRQ_STUB 32
IRQ_STUB 33
IRQ_STUB 34
IRQ_STUB 35
IRQ_STUB 36
IRQ_STUB 37
IRQ_STUB 38
IRQ_STUB 39
IRQ_STUB 40
IRQ_STUB 41
IRQ_STUB 42
IRQ_STUB 43
IRQ_STUB 44
IRQ_STUB 45
IRQ_STUB 46
IRQ_STUB 47

MSI_STUB 0
MSI_STUB 1
MSI_STUB 2
MSI_STUB 3
MSI_STUB 4
MSI_STUB 5
MSI_STUB 6
MSI_STUB 7
MSI_STUB 8
MSI_STUB 9
MSI_STUB 10
MSI_STUB 11
MSI_STUB 12
MSI_STUB 13
MSI_STUB 14
MSI_STUB 15
MSI_STUB 16
MSI_STUB 17
MSI_STUB 18
MSI_STUB 19
MSI_STUB 20
MSI_STUB 21
MSI_STUB 22
MSI_STUB 23
MSI_STUB 24
MSI_STUB 25
MSI_STUB 26
MSI_STUB 27
MSI_STUB 28
MSI_STUB 29
MSI_STUB 30
MSI_STUB 31
MSI_STUB 32
MSI_STUB 33
MSI_STUB 34
MSI_STUB 35
MSI_STUB 36
MSI_STUB 37
MSI_STUB 38
MSI_STUB 39
MSI_STUB 40
MSI_STUB 41
MSI_STUB 42
MSI_STUB 43
MSI_STUB 44
MSI_STUB 45
MSI_STUB 46
MSI_STUB 47
MSI_STUB 48
MSI_STUB 49
MSI_STUB 50
MSI_STUB 51
MSI_STUB 52
MSI_STUB 53
MSI_STUB 54
MSI_STUB 55
MSI_STUB 56
MSI_STUB 57
MSI_STUB 58
MSI_STUB 59
MSI_STUB 60
MSI_STUB 61
MSI_STUB 62
MSI_STUB 63

IRQ_BODY apic_timer_stub, 0, apic_timer_dispatch
IRQ_BODY apic_resched_stub, 0, smp_resched_dispatch
IRQ_BODY apic_error_stub, 0, apic_error_dispatch

; The spurious vector is delivered without setting ISR, so an EOI here would
; retire an unrelated in-service interrupt. No state is touched.
apic_spurious_stub:
    iretq

section .data
irq_stubs:
    dq irq_stub0
    dq irq_stub1
    dq irq_stub2
    dq irq_stub3
    dq irq_stub4
    dq irq_stub5
    dq irq_stub6
    dq irq_stub7
    dq irq_stub8
    dq irq_stub9
    dq irq_stub10
    dq irq_stub11
    dq irq_stub12
    dq irq_stub13
    dq irq_stub14
    dq irq_stub15
    dq irq_stub16
    dq irq_stub17
    dq irq_stub18
    dq irq_stub19
    dq irq_stub20
    dq irq_stub21
    dq irq_stub22
    dq irq_stub23
    dq irq_stub24
    dq irq_stub25
    dq irq_stub26
    dq irq_stub27
    dq irq_stub28
    dq irq_stub29
    dq irq_stub30
    dq irq_stub31
    dq irq_stub32
    dq irq_stub33
    dq irq_stub34
    dq irq_stub35
    dq irq_stub36
    dq irq_stub37
    dq irq_stub38
    dq irq_stub39
    dq irq_stub40
    dq irq_stub41
    dq irq_stub42
    dq irq_stub43
    dq irq_stub44
    dq irq_stub45
    dq irq_stub46
    dq irq_stub47
msi_stubs:
    dq msi_stub0
    dq msi_stub1
    dq msi_stub2
    dq msi_stub3
    dq msi_stub4
    dq msi_stub5
    dq msi_stub6
    dq msi_stub7
    dq msi_stub8
    dq msi_stub9
    dq msi_stub10
    dq msi_stub11
    dq msi_stub12
    dq msi_stub13
    dq msi_stub14
    dq msi_stub15
    dq msi_stub16
    dq msi_stub17
    dq msi_stub18
    dq msi_stub19
    dq msi_stub20
    dq msi_stub21
    dq msi_stub22
    dq msi_stub23
    dq msi_stub24
    dq msi_stub25
    dq msi_stub26
    dq msi_stub27
    dq msi_stub28
    dq msi_stub29
    dq msi_stub30
    dq msi_stub31
    dq msi_stub32
    dq msi_stub33
    dq msi_stub34
    dq msi_stub35
    dq msi_stub36
    dq msi_stub37
    dq msi_stub38
    dq msi_stub39
    dq msi_stub40
    dq msi_stub41
    dq msi_stub42
    dq msi_stub43
    dq msi_stub44
    dq msi_stub45
    dq msi_stub46
    dq msi_stub47
    dq msi_stub48
    dq msi_stub49
    dq msi_stub50
    dq msi_stub51
    dq msi_stub52
    dq msi_stub53
    dq msi_stub54
    dq msi_stub55
    dq msi_stub56
    dq msi_stub57
    dq msi_stub58
    dq msi_stub59
    dq msi_stub60
    dq msi_stub61
    dq msi_stub62
    dq msi_stub63
