.section .rodata
.macro blob name file
.global \name, \name\()_end
\name:
.incbin "\file"
\name\()_end:
.endm
blob browser browser
blob renderer nb-renderer
blob gpu nb-gpu
blob network nb-network
blob nutex nutex
blob preview preview
blob ui bundle.html
.section .note.GNU-stack,"",@progbits
