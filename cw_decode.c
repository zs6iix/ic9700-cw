#!/usr/bin/env bash
set -e

echo "=== 1. Checking dependencies ==="
for cmd in git python3 arm-none-eabi-gcc; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        echo "Missing '$cmd'. Install it first:"
        echo "  Ubuntu/Debian: sudo apt update && sudo apt install -y git python3 gcc-arm-none-eabi"
        echo "  macOS:         brew install git python3 arm-none-eabi-gcc"
        exit 1
    fi
done

echo "=== 2. Fetching SQ6EMM ICAP SDK ==="
rm -rf icap-sdk-build
git clone --depth 1 https://github.com icap-sdk-build
cd icap-sdk-build

echo "=== 3. Writing CW Decoder Source ==="
mkdir -p apps/cwdec
cat << 'EOF' > apps/cwdec/cw_decode.c
#include "icap.h"
#include <stdint.h>
#include <stddef.h>

#define SAMPLE_RATE 8000
#define FRAME_LEN   80
#define GOERTZEL_COEFF_Q14 29196 /* 600 Hz @ 8000 Hz */

static const char MORSE_TREE[64] = {
    ' ', ' ', 'E', 'T', 'I', 'A', 'N', 'M',
    'S', 'U', 'R', 'W', 'D', 'K', 'G', 'O',
    'H', 'V', 'F', ' ', 'L', ' ', 'P', 'J',
    'B', 'X', 'C', 'Y', 'Z', 'Q', ' ', ' ',
    '5', '4', ' ', '3', ' ', ' ', ' ', '2',
    ' ', ' ', '+', ' ', ' ', ' ', ' ', '1',
    '6', '=', '/', ' ', ' ', ' ', ' ', ' ',
    '7', ' ', ' ', ' ', '8', ' ', '9', '0'
};

static void fmt_status(char *buf, int wpm, uint32_t mag) {
    const char *p = "CW RX | WPM: ";
    int idx = 0;
    while (*p) buf[idx++] = *p++;
    if (wpm >= 10) buf[idx++] = '0' + (wpm / 10);
    buf[idx++] = '0' + (wpm % 10);
    buf[idx++] = ' ';
    buf[idx++] = '|';
    buf[idx++] = ' ';
    buf[idx++] = (mag > 0) ? '*' : '.';
    buf[idx] = '\0';
}

static uint32_t detect_tone(const int16_t *samples) {
    int32_t q0 = 0, q1 = 0, q2 = 0;
    for (int i = 0; i < FRAME_LEN; i++) {
        int32_t x = samples[i] >> 4;
        q0 = ((GOERTZEL_COEFF_Q14 * q1) >> 14) - q2 + x;
        q2 = q1;
        q1 = q0;
    }
    int64_t mag = (int64_t)q1 * q1 + (int64_t)q2 * q2 - (((int64_t)q1 * q2 * GOERTZEL_COEFF_Q14) >> 14);
    return (mag > 0) ? (uint32_t)(mag >> 10) : 0;
}

int app_main(const struct icap_svc *svc) {
    icap_use(svc);
    icap_clear();
    icap_set_line(0, "IC-9700 CW Decoder (600 Hz)");
    icap_set_line(1, "Tune signal to 600 Hz pitch");

    if (icap_audio_rate() != SAMPLE_RATE) {
        icap_set_line(3, "Error: Expected 8kHz audio");
        while (!icap_should_stop()) icap_sleep_ms(100);
        return -1;
    }

    int16_t audio_buf[FRAME_LEN];
    char line_buf[48];
    int line_pos = 0;

    uint32_t noise_floor = 50;
    uint32_t peak_level = 500;
    int tone_active = 0;
    uint32_t state_ms = 0;
    uint32_t dit_ms = 60;
    int tree_idx = 1;
    int space_sent = 1;
    uint32_t ui_timer = 0;

    while (!icap_should_stop()) {
        int n = icap_audio_read(audio_buf, FRAME_LEN);
        if (n < FRAME_LEN) {
            icap_sleep_ms(5);
            continue;
        }

        uint32_t mag = detect_tone(audio_buf);

        if (mag > peak_level) peak_level = (peak_level * 3 + mag) >> 2;
        else peak_level = (peak_level * 127 + noise_floor) >> 7;

        if (mag < noise_floor) noise_floor = (noise_floor * 7 + mag) >> 3;
        else noise_floor = (noise_floor * 255 + mag) >> 8;

        uint32_t thresh = noise_floor + ((peak_level - noise_floor) >> 2);
        if (thresh < 150) thresh = 150;

        int is_tone = (mag > thresh);

        if (is_tone == tone_active) {
            state_ms += 10;
        } else {
            if (tone_active && state_ms >= 20) {
                if (state_ms < dit_ms * 2) {
                    tree_idx = tree_idx * 2;
                    dit_ms = (dit_ms * 3 + state_ms) >> 2;
                } else {
                    tree_idx = tree_idx * 2 + 1;
                    dit_ms = (dit_ms * 3 + (state_ms / 3)) >> 2;
                }
                if (dit_ms < 30) dit_ms = 30;
                if (dit_ms > 150) dit_ms = 150;
                space_sent = 0;
            }
            tone_active = is_tone;
            state_ms = 10;
        }

        if (!tone_active) {
            if (tree_idx > 1 && state_ms >= (dit_ms * 25) / 10) {
                char c = (tree_idx < 64) ? MORSE_TREE[tree_idx] : '?';
                if (line_pos < (int)sizeof(line_buf) - 2) {
                    line_buf[line_pos++] = c;
                    line_buf[line_pos] = '\0';
                }
                tree_idx = 1;
            }
            if (!space_sent && tree_idx == 1 && state_ms >= dit_ms * 6) {
                if (line_pos < (int)sizeof(line_buf) - 2) {
                    line_buf[line_pos++] = ' ';
                    line_buf[line_pos] = '\0';
                }
                space_sent = 1;
            }
        }

        if (line_pos >= 36 || (!tone_active && line_pos > 0 && state_ms >= dit_ms * 14)) {
            icap_decode_out(line_buf);
            icap_set_line(4, line_buf);
            line_pos = 0;
            line_buf[0] = '\0';
        }

        ui_timer += 10;
        if (ui_timer >= 250) {
            char status[32];
            int wpm = (dit_ms > 0) ? (1200 / dit_ms) : 20;
            fmt_status(status, wpm, tone_active ? mag : 0);
            icap_set_line(2, status);
            ui_timer = 0;
        }
    }
    return 0;
}
EOF

echo "=== 4. Compiling & Packaging CWDEC.APP ==="
# Uses the SDK's native build script structure if present, or direct gcc + mkapp.py
if [ -f "examples/hello/build.sh" ]; then
    cp examples/hello/build.sh apps/cwdec/build.sh
    sed -i.bak 's/hello/cw_decode/g; s/HELLO/CWDEC/g' apps/cwdec/build.sh
    cd apps/cwdec && bash build.sh
    cp CWDEC.APP ../../../CWDEC.APP
else
    arm-none-eabi-gcc -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -mthumb \
        -O2 -ffreestanding -fno-builtin -nostdlib -fPIE \
        -I. -c apps/cwdec/cw_decode.c -o apps/cwdec/cw_decode.o
    arm-none-eabi-gcc -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -mthumb \
        -ffreestanding -nostdlib -c tools/icap_start.S -o apps/cwdec/icap_start.o
    arm-none-eabi-gcc -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -mthumb \
        -nostdlib -pie -Wl,-T,tools/app.ld \
        apps/cwdec/icap_start.o apps/cwdec/cw_decode.o -lgcc -o apps/cwdec/cw_decode.elf
    python3 tools/mkapp.py --mode CW-D --background apps/cwdec/cw_decode.elf ../CWDEC.APP
fi

echo "=== DONE! Copy CWDEC.APP to \IC-9700\Apps\ on your SD card ==="
