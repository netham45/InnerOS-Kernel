.section .rodata
message:
    .ascii "hello\n"
.set message_length, . - message

.section .text
.global _start
.type _start,@function
_start:
    mov $1, %eax
    mov $1, %edi
    lea message(%rip), %rsi
    mov $message_length, %edx
    syscall
    mov $231, %eax
    xor %edi, %edi
    syscall
.size _start, . - _start

.section .note.GNU-stack,"",@progbits
