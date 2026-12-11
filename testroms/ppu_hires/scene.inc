.include "pupsnes.inc"

; One column per 16 samples. Mode 5 overlaps 16x8 BG1 and high-priority
; BG2. Mode 6 uses 16x16 BG1 and independently enabled H and V offsets.
.macro Upload Address, Source, Count
    ldx #Address
    stx $2116
    lda #1
    sta $4370
    lda #$18
    sta $4371
    ldx #Source
    stx $4372
    stz $4374
    ldx #Count
    stx $4375
    lda #$80
    sta $420B
.endmacro

.segment "CODE"
start:
    sei
    cld
    clc
    xce
    rep #$10
    .i16
    .a8
    ldx #$1FFF
    txs
    lda #$80
    sta $2100
    sta $2115
    stz $4200
    stz $420C
    Upload $0000, map1, 2048
    Upload $0400, map2, 2048
    Upload $0800, offsets, 128
    Upload $1000, tiles, 576
    Upload $2000, stripes, 32
    stz $2121
    ldx #0
palette_loop:
    lda palette,x
    sta $2122
    inx
    cpx #128
    bne palette_loop
    stz $2106
    stz $2107
    lda #4
    sta $2108
    lda #8
    sta $2109
    lda #$21
    sta $210B
    lda #3
    sta $210D
    stz $210D
    lda #2
    sta $210E
    stz $210E
    stz $210F
    stz $210F
    stz $2110
    stz $2110
    stz $2111
    stz $2111
    stz $2112
    stz $2112
    lda #3
    sta $212C
    sta $212D
    stz $212E
    stz $212F
    stz $2130
    stz $2131
.ifdef Interlace
    lda #1
    sta $2133
.else
    stz $2133
.endif
.if Mode = 5
    lda #5
.else
    lda #$16
.endif
    sta $2105
    lda #$0F
    sta $2100
hold:
    bra hold

map1:
    .repeat 32, Row
        .repeat 32, Col
            .word ((1 + (Col & 1)) << 10) | ((Col & 2) << 13) | ((Row & 1) << 15) | ((Col & 4) << 11)
        .endrepeat
    .endrepeat
map2:
    .repeat 1024
        .word $2400
    .endrepeat
offsets:
    .repeat 32, Col
        .word $4000 | ((1 - (Col & 1)) << 13) | 32
    .endrepeat
    .repeat 32, Col
        .word ((Col & 2) << 12) | 9
    .endrepeat
tiles:
    .repeat 18, Tile
        .repeat 8
            .byte $55, (Tile & 1) * $FF
        .endrepeat
        .repeat 8, Row
            .byte (Row & 1) * $FF, (Tile / 16) * $FF
        .endrepeat
    .endrepeat
stripes:
    .repeat 8
        .byte $FF, $00
    .endrepeat
    .repeat 8
        .byte $00, $FF
    .endrepeat
palette:
    .repeat 64, Index
        .word (Index & 31) | ((Index / 16) << 8) | ((Index & 7) << 12)
    .endrepeat

.segment "HEADER"
    .byte "PUPSNES HIRES MODE ", $30 + Mode, $00
    PUPSNES_LOROM_HEADER_BYTES
PUPSNES_RESET_VECTORS start
