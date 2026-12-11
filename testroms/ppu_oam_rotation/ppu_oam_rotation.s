.include "pupsnes.inc"

; Eight fields per case. Backdrop RGB encodes rotation, offset bit 1, bit 0.
; Each opaque sprite row is a white start bit and the seven-bit OBJ index.
.segment "CODE"
reset:
    sei
    cld
    clc
    xce
    rep #$30
    .a16
    lda #0          ; Clear hidden B before transferring A to 16-bit X.
    .i16
    sep #$20
    .a8
    ldx #$1fff
    txs
    stz $4200
    stz $420b
    stz $420c
    lda #$80
    sta $2100
    sta $2115
    stz $2101
    stz $2105
    stz $212d
    stz $212e
    stz $212f
    stz $2130
    stz $2131
    stz $2133
    lda #$10
    sta $212c

    stz $2116
    stz $2117
    ldx #0
upload:
    lda tiles,x
    sta $2118
    inx
    lda tiles,x
    sta $2119
    inx
    cpx #4096
    bne upload

    lda #$81
    sta $2121
    stz $2122
    stz $2122
    lda #$ff
    sta $2122
    lda #$7f
    sta $2122

    stz $2102
    stz $2103
    ldx #0
sprite:
    lda #124
    sta $2104
    lda #63
    sta $2104
    txa
    sta $2104
    stz $2104
    inx
    cpx #128
    bne sprite
    ldx #32
high_table:
    stz $2104
    dex
    bne high_table

    ldy #0
wait_active:
    bit $4212
    bmi wait_active
wait_blank:
    bit $4212
    bpl wait_blank
    ; Release forced blank BEFORE parking. First-line release can reload OAM.
    lda #$0f
    sta $2100
    tya
    lsr
    lsr
    and #14
    tax
    stz $2121
    lda backdrops,x
    sta $2122
    lda backdrops+1,x
    sta $2122

    ; Re-park every VBlank after automatic reload. Record 17, bytes 68..71.
    lda #34
    sta $2102
    tya
    and #32
    asl
    asl
    sta $2103
    tya
    lsr
    lsr
    lsr
    and #3
    tax
    beq done
advance:
    lda $2138
    dex
    bne advance
done:
    iny
    bra wait_active

.segment "RODATA"
backdrops:
    .word $1084, $4084, $1204, $4204, $1090, $4090, $1210, $4210
tiles:
    .repeat 128, index
        .repeat 8
            .byte $7f-index, $80+index
        .endrepeat
        .res 16, 0
    .endrepeat

.segment "HEADER"
    .byte "PUPSNES OAM ROTATION "
    .byte $20, 0, 5, 0, 1, 0, 0
    .word $4004, $bffb
PUPSNES_RESET_VECTORS reset
