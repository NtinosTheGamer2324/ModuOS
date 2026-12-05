
section .multiboot_header

header_start:
    ; Magic number
    dd 0xe85250d6

    ; Architecture: i386
    dd 0

    ; Header length
    dd header_end - header_start

    ; Checksum
    dd -(0xe85250d6 + 0 + (header_end - header_start))

    ; Request a linear framebuffer
    align 8
    dw 5
    dw 0
    dd 20
    dd 1024
    dd 768
    dd 32

    ; Request SMBIOS information
    align 8
    dw 1          ; INFORMATION_REQUEST
    dw 1          ; OPTIONAL (GRUB may ignore if unsupported)
    dd 12         ; Tag size
    dd 13         ; Requested MBI tag: SMBIOS

    ; End tag
    align 8
    dw 0
    dw 0
    dd 8

header_end:
