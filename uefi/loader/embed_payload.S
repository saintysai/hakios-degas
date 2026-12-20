.section .rdata,"dr"
.balign 16
.global degas_embedded_payload_start
.global degas_embedded_payload_end
degas_embedded_payload_start:
#ifdef DEGAS_EMBED_PAYLOAD_FILE
.incbin DEGAS_EMBED_PAYLOAD_FILE
#endif
degas_embedded_payload_end:
