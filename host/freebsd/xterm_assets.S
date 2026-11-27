.section .rodata
.balign 16
.globl lkl_xterm_js_start
.globl lkl_xterm_js_end
lkl_xterm_js_start:
.incbin "vendor/xterm/xterm.js"
lkl_xterm_js_end:
.balign 16
.globl lkl_xterm_fit_js_start
.globl lkl_xterm_fit_js_end
lkl_xterm_fit_js_start:
.incbin "vendor/xterm/addon-fit.js"
lkl_xterm_fit_js_end:
.balign 16
.globl lkl_xterm_css_start
.globl lkl_xterm_css_end
lkl_xterm_css_start:
.incbin "vendor/xterm/xterm.css"
lkl_xterm_css_end:
.section .note.GNU-stack,"",@progbits
