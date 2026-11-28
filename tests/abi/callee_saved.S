/* F1 ABI conformance probe (GNU as, Intel syntax, -no-pie).
 *
 * Sets sentinels in every callee-saved GPR, calls a compiler-generated
 * exported function, then verifies both the return value and the sentinels.
 * Exit status: 0 = OK, 2 = wrong result, 3..7 = clobbered rbx/r12/r13/r14/r15.
 */
.intel_syntax noprefix
.section .rodata
.L_ok:    .string "OK"
.L_fail:  .string "FAIL callee_saved code=%lld"

.text
.globl main
.type main, @function
main:
    push rbp
    mov rbp, rsp
    push rbx
    push r12
    push r13
    push r14
    push r15
    sub rsp, 8                     /* status slot [rbp-48]; rsp 16B aligned */

    movabs rbx, 0x1111111111111111
    movabs r12, 0x2222222222222222
    movabs r13, 0x3333333333333333
    movabs r14, 0x4444444444444444
    movabs r15, 0x5555555555555555
    mov rdi, 41
    call sml_abi_probe

    mov QWORD PTR [rbp-48], 0
    cmp rax, 42
    jne .Lbad_result

    movabs rcx, 0x1111111111111111
    cmp rbx, rcx
    je .Lchk2
    mov QWORD PTR [rbp-48], 3
    jmp .Lfail
.Lchk2:
    movabs rcx, 0x2222222222222222
    cmp r12, rcx
    je .Lchk3
    mov QWORD PTR [rbp-48], 4
    jmp .Lfail
.Lchk3:
    movabs rcx, 0x3333333333333333
    cmp r13, rcx
    je .Lchk4
    mov QWORD PTR [rbp-48], 5
    jmp .Lfail
.Lchk4:
    movabs rcx, 0x4444444444444444
    cmp r14, rcx
    je .Lchk5
    mov QWORD PTR [rbp-48], 6
    jmp .Lfail
.Lchk5:
    movabs rcx, 0x5555555555555555
    cmp r15, rcx
    je .Lall_ok
    mov QWORD PTR [rbp-48], 7
    jmp .Lfail

.Lall_ok:
    lea rdi, [rip+.L_ok]
    call puts
    xor eax, eax
    jmp .Lexit

.Lbad_result:
    mov QWORD PTR [rbp-48], 2
.Lfail:
    lea rdi, [rip+.L_fail]
    mov rsi, QWORD PTR [rbp-48]
    xor eax, eax
    call printf
    mov rdi, 10
    call putchar
    mov eax, DWORD PTR [rbp-48]

.Lexit:
    add rsp, 8
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    ret
.size main, .-main
.section .note.GNU-stack,"",@progbits
