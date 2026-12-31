.section .rodata.initramfs,"a",@progbits
.balign 16
.global __initramfs_start
.global __initramfs_end
__initramfs_start:
.incbin MANSON_INITRAMFS
__initramfs_end:
.section .note.GNU-stack,"",@progbits
