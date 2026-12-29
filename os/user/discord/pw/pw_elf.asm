; pw_elf.asm -- screen-share: the shared object's own parts for libpipewire-0.3.so.0 (pw.h), which pw.ld puts at address 0.
;
; DeviOS's ld makes static programs only; the ELF header, four program headers (code and tables read-only and executable;
; .dynamic, data and bss writable; PT_DYNAMIC; PT_GNU_STACK, so that glibc 2.41 does not refuse it for an executable stack), a
; SysV hash table with one bucket, the 67 functions Discord's voice module looks up (pipewire_stubs.cc: without every one of
; them it uses none), their names, .dynamic with the soname and no DT_NEEDED: nothing to bind, no relocations.  The addresses
; are the linker's, from address 0, which is what the loader adds its base to.  And pwi_sys, the one way to the system (no
; libc).
;
; The list of names is in the order of Discord's own list; a function added here needs its definition in pw_*.c.
bits 64

extern __pw_rx_end, __pw_rw, __pw_rw_file, __pw_rw_mem
extern pw_client_info_free, pw_context_connect, pw_context_connect_fd, pw_context_destroy, pw_context_get_properties, pw_context_new
extern pw_context_update_properties, pw_core_disconnect, pw_deinit, pw_device_info_free, pw_factory_info_free, pw_get_library_version
extern pw_init, pw_link_info_free, pw_loop_destroy, pw_loop_new, pw_main_loop_destroy, pw_main_loop_get_loop
extern pw_main_loop_new, pw_main_loop_quit, pw_main_loop_run, pw_module_info_free, pw_node_info_free, pw_port_info_free
extern pw_properties_clear, pw_properties_copy, pw_properties_free, pw_properties_get, pw_properties_new, pw_properties_new_dict
extern pw_properties_new_string, pw_properties_set, pw_proxy_add_listener, pw_proxy_destroy, pw_proxy_get_id, pw_proxy_get_type
extern pw_stream_add_listener, pw_stream_connect, pw_stream_dequeue_buffer, pw_stream_destroy, pw_stream_disconnect, pw_stream_flush
extern pw_stream_get_name, pw_stream_get_node_id, pw_stream_get_properties, pw_stream_get_state, pw_stream_new, pw_stream_queue_buffer
extern pw_stream_set_active, pw_stream_set_control, pw_stream_set_error, pw_stream_state_as_string, pw_stream_update_params, pw_thread_loop_accept
extern pw_thread_loop_destroy, pw_thread_loop_get_loop, pw_thread_loop_get_time, pw_thread_loop_in_thread, pw_thread_loop_lock, pw_thread_loop_new
extern pw_thread_loop_signal, pw_thread_loop_start, pw_thread_loop_stop, pw_thread_loop_timed_wait, pw_thread_loop_timed_wait_full, pw_thread_loop_unlock
extern pw_thread_loop_wait

section .pwhead progbits alloc noexec nowrite align=16
ehdr:   db 0x7F, "ELF", 2, 1, 1, 0
        times 8 db 0
        dw 3                            ; ET_DYN
        dw 62                           ; x86-64
        dd 1
        dq 0                            ; no entry
        dq phdr - ehdr
        dq 0                            ; no section headers
        dd 0
        dw 64, 56, 4, 64, 0, 0

phdr:   dd 1, 5                         ; PT_LOAD, R+X: the headers, the tables, code, constants
        dq 0, 0, 0, __pw_rx_end, __pw_rx_end, 0x1000
        dd 1, 6                         ; PT_LOAD, R+W: .dynamic, data, bss (from a page of its own)
        dq __pw_rw, __pw_rw, __pw_rw, __pw_rw_file, __pw_rw_mem, 0x1000
        dd 2, 6                         ; PT_DYNAMIC
        dq dynamic, dynamic, dynamic, dyn_end - dynamic, dyn_end - dynamic, 8
        dd 0x6474E551, 6                ; PT_GNU_STACK: no executable stack
        dq 0, 0, 0, 0, 0, 16

NSYM    equ 67
hash:   dd 1, NSYM + 1                  ; one bucket: every lookup walks the chain and compares the names
        dd 1                            ; bucket 0: symbol 1
        dd 0                            ; chain[0]
%assign i 2
%rep NSYM - 1
        dd i                            ; chain[i - 1] = i
%assign i i + 1
%endrep
        dd 0                            ; the last one ends the chain

        align 8
%macro SYM 2
        dd %1 - dynstr
        db 0x12, 0                      ; STB_GLOBAL, STT_FUNC; default visibility
        dw 7                            ; any section but SHN_UNDEF and SHN_ABS
        dq %2, 16
%endmacro
dynsym: times 24 db 0                   ; symbol 0
        SYM n01, pw_client_info_free
        SYM n02, pw_context_connect
        SYM n03, pw_context_connect_fd
        SYM n04, pw_context_destroy
        SYM n05, pw_context_get_properties
        SYM n06, pw_context_new
        SYM n07, pw_context_update_properties
        SYM n08, pw_core_disconnect
        SYM n09, pw_deinit
        SYM n10, pw_device_info_free
        SYM n11, pw_factory_info_free
        SYM n12, pw_get_library_version
        SYM n13, pw_init
        SYM n14, pw_link_info_free
        SYM n15, pw_loop_destroy
        SYM n16, pw_loop_new
        SYM n17, pw_main_loop_destroy
        SYM n18, pw_main_loop_get_loop
        SYM n19, pw_main_loop_new
        SYM n20, pw_main_loop_quit
        SYM n21, pw_main_loop_run
        SYM n22, pw_module_info_free
        SYM n23, pw_node_info_free
        SYM n24, pw_port_info_free
        SYM n25, pw_properties_clear
        SYM n26, pw_properties_copy
        SYM n27, pw_properties_free
        SYM n28, pw_properties_get
        SYM n29, pw_properties_new
        SYM n30, pw_properties_new_dict
        SYM n31, pw_properties_new_string
        SYM n32, pw_properties_set
        SYM n33, pw_proxy_add_listener
        SYM n34, pw_proxy_destroy
        SYM n35, pw_proxy_get_id
        SYM n36, pw_proxy_get_type
        SYM n37, pw_stream_add_listener
        SYM n38, pw_stream_connect
        SYM n39, pw_stream_dequeue_buffer
        SYM n40, pw_stream_destroy
        SYM n41, pw_stream_disconnect
        SYM n42, pw_stream_flush
        SYM n43, pw_stream_get_name
        SYM n44, pw_stream_get_node_id
        SYM n45, pw_stream_get_properties
        SYM n46, pw_stream_get_state
        SYM n47, pw_stream_new
        SYM n48, pw_stream_queue_buffer
        SYM n49, pw_stream_set_active
        SYM n50, pw_stream_set_control
        SYM n51, pw_stream_set_error
        SYM n52, pw_stream_state_as_string
        SYM n53, pw_stream_update_params
        SYM n54, pw_thread_loop_accept
        SYM n55, pw_thread_loop_destroy
        SYM n56, pw_thread_loop_get_loop
        SYM n57, pw_thread_loop_get_time
        SYM n58, pw_thread_loop_in_thread
        SYM n59, pw_thread_loop_lock
        SYM n60, pw_thread_loop_new
        SYM n61, pw_thread_loop_signal
        SYM n62, pw_thread_loop_start
        SYM n63, pw_thread_loop_stop
        SYM n64, pw_thread_loop_timed_wait
        SYM n65, pw_thread_loop_timed_wait_full
        SYM n66, pw_thread_loop_unlock
        SYM n67, pw_thread_loop_wait

dynstr: db 0
soname: db "libpipewire-0.3.so.0", 0
n01:    db "pw_client_info_free", 0
n02:    db "pw_context_connect", 0
n03:    db "pw_context_connect_fd", 0
n04:    db "pw_context_destroy", 0
n05:    db "pw_context_get_properties", 0
n06:    db "pw_context_new", 0
n07:    db "pw_context_update_properties", 0
n08:    db "pw_core_disconnect", 0
n09:    db "pw_deinit", 0
n10:    db "pw_device_info_free", 0
n11:    db "pw_factory_info_free", 0
n12:    db "pw_get_library_version", 0
n13:    db "pw_init", 0
n14:    db "pw_link_info_free", 0
n15:    db "pw_loop_destroy", 0
n16:    db "pw_loop_new", 0
n17:    db "pw_main_loop_destroy", 0
n18:    db "pw_main_loop_get_loop", 0
n19:    db "pw_main_loop_new", 0
n20:    db "pw_main_loop_quit", 0
n21:    db "pw_main_loop_run", 0
n22:    db "pw_module_info_free", 0
n23:    db "pw_node_info_free", 0
n24:    db "pw_port_info_free", 0
n25:    db "pw_properties_clear", 0
n26:    db "pw_properties_copy", 0
n27:    db "pw_properties_free", 0
n28:    db "pw_properties_get", 0
n29:    db "pw_properties_new", 0
n30:    db "pw_properties_new_dict", 0
n31:    db "pw_properties_new_string", 0
n32:    db "pw_properties_set", 0
n33:    db "pw_proxy_add_listener", 0
n34:    db "pw_proxy_destroy", 0
n35:    db "pw_proxy_get_id", 0
n36:    db "pw_proxy_get_type", 0
n37:    db "pw_stream_add_listener", 0
n38:    db "pw_stream_connect", 0
n39:    db "pw_stream_dequeue_buffer", 0
n40:    db "pw_stream_destroy", 0
n41:    db "pw_stream_disconnect", 0
n42:    db "pw_stream_flush", 0
n43:    db "pw_stream_get_name", 0
n44:    db "pw_stream_get_node_id", 0
n45:    db "pw_stream_get_properties", 0
n46:    db "pw_stream_get_state", 0
n47:    db "pw_stream_new", 0
n48:    db "pw_stream_queue_buffer", 0
n49:    db "pw_stream_set_active", 0
n50:    db "pw_stream_set_control", 0
n51:    db "pw_stream_set_error", 0
n52:    db "pw_stream_state_as_string", 0
n53:    db "pw_stream_update_params", 0
n54:    db "pw_thread_loop_accept", 0
n55:    db "pw_thread_loop_destroy", 0
n56:    db "pw_thread_loop_get_loop", 0
n57:    db "pw_thread_loop_get_time", 0
n58:    db "pw_thread_loop_in_thread", 0
n59:    db "pw_thread_loop_lock", 0
n60:    db "pw_thread_loop_new", 0
n61:    db "pw_thread_loop_signal", 0
n62:    db "pw_thread_loop_start", 0
n63:    db "pw_thread_loop_stop", 0
n64:    db "pw_thread_loop_timed_wait", 0
n65:    db "pw_thread_loop_timed_wait_full", 0
n66:    db "pw_thread_loop_unlock", 0
n67:    db "pw_thread_loop_wait", 0
dynstr_end:

section .pwdyn progbits alloc noexec write align=8
dynamic:
        dq 14, soname - dynstr          ; DT_SONAME
        dq 4, hash                      ; DT_HASH
        dq 5, dynstr                    ; DT_STRTAB
        dq 6, dynsym                    ; DT_SYMTAB
        dq 10, dynstr_end - dynstr      ; DT_STRSZ
        dq 11, 24                       ; DT_SYMENT
        dq 0, 0                         ; DT_NULL
dyn_end:

section .text progbits alloc exec nowrite align=16
global pwi_sys
pwi_sys:                                ; long pwi_sys(n, a, b, c, d, e, f): a Linux system call, -errno on failure
        mov rax, rdi
        mov rdi, rsi
        mov rsi, rdx
        mov rdx, rcx
        mov r10, r8
        mov r8, r9
        mov r9, [rsp + 8]
        syscall
        ret
