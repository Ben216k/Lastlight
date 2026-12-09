// The start of creport's added rtld. Loader starts the process at the first module it maps, which is this one when
// an rtld is present. rtld.c handles the crash; then the process exits. creport's own main never runs: returning into
// it hangs the console.

.section ".text.crt0", "ax"
.global __module_start
.hidden __module_start
__module_start:
    b __rtld_entry
    .word __nx_mod0 - __module_start

__rtld_entry:
    mov x2, x0              // the kernel's x0 and x1 for the main thread, for the record
    mov x3, x1
    adr x0, __module_start
    adrp x1, __dynamic_start__
    add x1, x1, #:lo12:__dynamic_start__
    bl rtld_main
    svc 0x7                 // ExitProcess

.section ".rodata.mod0", "a"
.align 2
__nx_mod0:
    .ascii "MOD0"
    .word __dynamic_start__ - __nx_mod0
    .word __bss_start__ - __nx_mod0
    .word __bss_end__ - __nx_mod0
    .word __eh_frame_hdr_start__ - __nx_mod0
    .word __eh_frame_hdr_end__ - __nx_mod0
    .word __module_object - __nx_mod0

.section ".bss.module_object", "aw", %nobits
.align 3
__module_object:
    .space 0x40
