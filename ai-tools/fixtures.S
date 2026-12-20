.section .rodata.digits,"a"
.balign 16
.global digits_model
digits_model:
.incbin "ai-tools/digits.tflite"
.balign 16
.global digits_cases, digits_end
digits_cases:
.incbin "ai-tools/digits.cases"
digits_end:
