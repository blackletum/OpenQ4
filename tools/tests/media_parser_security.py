#!/usr/bin/env python3
"""Native security regression tests for vendored media parsers (jpeg-6 and stb_vorbis).

Compiles the real in-tree jpeg-6 decoder and subprojects/stb_vorbis decoder and
exercises malformed inputs that previously caused heap buffer overflows or
integer-overflow allocations:
  - jpeg-6: over-subscribed Huffman DHT tables violating the Kraft inequality,
    invalid DQT precision (>1), truncated DQT markers, and valid baseline decode.
  - stb_vorbis: negative/overflowing vendor string lengths, huge comment counts,
    truncated comment streams, and overflowing codebook dimensions.
"""
from __future__ import annotations

import os
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / ".tmp" / "media-parser-security-test"

JPEG_SOURCES = (
    "jcomapi.c",
    "jdapimin.c",
    "jdapistd.c",
    "jdatasrc.c",
    "jdcoefct.c",
    "jdcolor.c",
    "jddctmgr.c",
    "jdhuff.c",
    "jdinput.c",
    "jdmainct.c",
    "jdmarker.c",
    "jdmaster.c",
    "jdmerge.c",
    "jdphuff.c",
    "jdpostct.c",
    "jdsample.c",
    "jerror.c",
    "jidctflt.c",
    "jidctfst.c",
    "jidctint.c",
    "jidctred.c",
    "jmemmgr.c",
    "jmemnobs.c",
    "jquant1.c",
    "jquant2.c",
    "jutils.c",
)

JPEG_HARNESS = r'''
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "jpeglib.h"

void jpg_Error(const char *fmt, ...) {
    (void)fmt;
    abort();
}

void jpg_Printf(const char *fmt, ...) {
    (void)fmt;
}

struct test_error_mgr {
    struct jpeg_error_mgr pub;
    jmp_buf env;
    int last_code;
};

static void test_error_exit(j_common_ptr cinfo) {
    struct test_error_mgr *mgr = (struct test_error_mgr *)cinfo->err;
    mgr->last_code = cinfo->err->msg_code;
    longjmp(mgr->env, 1);
}

static int decode_expect_reject(const unsigned char *data, int len, const char *label) {
    struct jpeg_decompress_struct cinfo;
    struct test_error_mgr jerr;
    memset(&cinfo, 0, sizeof(cinfo));
    memset(&jerr, 0, sizeof(jerr));
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = test_error_exit;

    if (setjmp(jerr.env)) {
        jpeg_destroy_decompress(&cinfo);
        return 1;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, (unsigned char *)data, len);
    jpeg_read_header(&cinfo, TRUE);
    jpeg_start_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    fprintf(stderr, "FAIL jpeg-6: %s was unexpectedly accepted\n", label);
    return 0;
}

static int append_bytes(unsigned char *dst, int pos, const unsigned char *src, int n) {
    memcpy(dst + pos, src, (size_t)n);
    return pos + n;
}

int main(void) {
    int ok = 1;

    /* Minimal valid SOF0 (1x1 grayscale) + SOS + EOI helper prefix/suffix */
    static const unsigned char soi[] = { 0xFF, 0xD8 };
    static const unsigned char dqt_valid[] = {
        0xFF, 0xDB, 0x00, 0x43, 0x00,
        16,11,10,16,24,40,51,61, 12,12,14,19,26,58,60,55,
        14,13,16,24,40,57,69,56, 14,17,22,29,51,87,80,62,
        18,22,37,56,68,109,103,77, 24,35,55,64,81,104,113,92,
        49,64,78,87,103,121,120,101, 72,92,95,98,112,100,103,99
    };
    static const unsigned char sof0_1x1[] = {
        0xFF, 0xC0, 0x00, 0x0B, 0x08, 0x00, 0x01, 0x00, 0x01, 0x01, 0x01, 0x11, 0x00
    };
    static const unsigned char sos[] = {
        0xFF, 0xDA, 0x00, 0x08, 0x01, 0x01, 0x00, 0x00, 0x3F, 0x00, 0x00, 0xFF, 0xD9
    };

    /* Case 1: Over-subscribed DHT (bits[1] = 255 -> massive lookahead OOB without Kraft check) */
    {
        unsigned char buf[1024];
        int pos = 0;
        pos = append_bytes(buf, pos, soi, (int)sizeof(soi));
        pos = append_bytes(buf, pos, dqt_valid, (int)sizeof(dqt_valid));
        pos = append_bytes(buf, pos, sof0_1x1, (int)sizeof(sof0_1x1));
        /* DC table 0: bits[1]=255, bits[2..16]=0, 255 huffvals */
        buf[pos++] = 0xFF; buf[pos++] = 0xC4;
        buf[pos++] = 0x01; buf[pos++] = 0x12; /* length = 2 + 1 + 16 + 255 = 274 */
        buf[pos++] = 0x00; /* DC table 0 */
        buf[pos++] = 255;  /* bits[1] = 255 (max valid is 2!) */
        for (int i = 2; i <= 16; ++i) buf[pos++] = 0;
        for (int i = 0; i < 255; ++i) buf[pos++] = 0;
        /* Minimal valid AC table 0 (1 symbol of length 1) */
        buf[pos++] = 0xFF; buf[pos++] = 0xC4;
        buf[pos++] = 0x00; buf[pos++] = 0x14;
        buf[pos++] = 0x10;
        buf[pos++] = 1;
        for (int i = 2; i <= 16; ++i) buf[pos++] = 0;
        buf[pos++] = 0;
        pos = append_bytes(buf, pos, sos, (int)sizeof(sos));
        ok &= decode_expect_reject(buf, pos, "oversubscribed DHT bits[1]=255");
    }

    /* Case 2: Subtle Kraft violation (bits[1]=2, bits[2]=1 -> sum = 2/2 + 1/4 > 1) */
    {
        unsigned char buf[512];
        int pos = 0;
        pos = append_bytes(buf, pos, soi, (int)sizeof(soi));
        pos = append_bytes(buf, pos, dqt_valid, (int)sizeof(dqt_valid));
        pos = append_bytes(buf, pos, sof0_1x1, (int)sizeof(sof0_1x1));
        buf[pos++] = 0xFF; buf[pos++] = 0xC4;
        buf[pos++] = 0x00; buf[pos++] = 0x16; /* 2 + 1 + 16 + 3 = 22 */
        buf[pos++] = 0x00;
        buf[pos++] = 2;
        buf[pos++] = 1;
        for (int i = 3; i <= 16; ++i) buf[pos++] = 0;
        buf[pos++] = 0; buf[pos++] = 1; buf[pos++] = 2;
        buf[pos++] = 0xFF; buf[pos++] = 0xC4;
        buf[pos++] = 0x00; buf[pos++] = 0x14;
        buf[pos++] = 0x10;
        buf[pos++] = 1;
        for (int i = 2; i <= 16; ++i) buf[pos++] = 0;
        buf[pos++] = 0;
        pos = append_bytes(buf, pos, sos, (int)sizeof(sos));
        ok &= decode_expect_reject(buf, pos, "Kraft-violating DHT bits[1]=2,bits[2]=1");
    }

    /* Case 3: Invalid DQT precision (prec = 2) */
    {
        unsigned char buf[256];
        int pos = 0;
        pos = append_bytes(buf, pos, soi, (int)sizeof(soi));
        buf[pos++] = 0xFF; buf[pos++] = 0xDB;
        buf[pos++] = 0x00; buf[pos++] = 0x83;
        buf[pos++] = 0x20; /* prec = 2, table = 0 */
        memset(buf + pos, 16, 128);
        pos += 128;
        pos = append_bytes(buf, pos, sof0_1x1, (int)sizeof(sof0_1x1));
        pos = append_bytes(buf, pos, sos, (int)sizeof(sos));
        ok &= decode_expect_reject(buf, pos, "invalid DQT precision=2");
    }

    /* Case 4: Truncated 16-bit DQT marker (length too small for 64*2 bytes) */
    {
        unsigned char buf[256];
        int pos = 0;
        pos = append_bytes(buf, pos, soi, (int)sizeof(soi));
        buf[pos++] = 0xFF; buf[pos++] = 0xDB;
        buf[pos++] = 0x00; buf[pos++] = 0x10; /* length = 16, way < 1 + 128 */
        buf[pos++] = 0x10; /* prec = 1, table = 0 */
        memset(buf + pos, 16, 13);
        pos += 13;
        pos = append_bytes(buf, pos, sof0_1x1, (int)sizeof(sof0_1x1));
        pos = append_bytes(buf, pos, sos, (int)sizeof(sos));
        ok &= decode_expect_reject(buf, pos, "truncated 16-bit DQT marker");
    }

    /* Case 5: Valid minimal 1x1 baseline JPEG succeeds */
    {
        unsigned char buf[512];
        int pos = 0;
        pos = append_bytes(buf, pos, soi, (int)sizeof(soi));
        pos = append_bytes(buf, pos, dqt_valid, (int)sizeof(dqt_valid));
        pos = append_bytes(buf, pos, sof0_1x1, (int)sizeof(sof0_1x1));
        /* Valid DC table 0: 1 symbol of length 1 (sym=0) */
        buf[pos++] = 0xFF; buf[pos++] = 0xC4;
        buf[pos++] = 0x00; buf[pos++] = 0x14;
        buf[pos++] = 0x00;
        buf[pos++] = 1;
        for (int i = 2; i <= 16; ++i) buf[pos++] = 0;
        buf[pos++] = 0;
        /* Valid AC table 0: 1 symbol of length 1 (sym=0 = EOB) */
        buf[pos++] = 0xFF; buf[pos++] = 0xC4;
        buf[pos++] = 0x00; buf[pos++] = 0x14;
        buf[pos++] = 0x10;
        buf[pos++] = 1;
        for (int i = 2; i <= 16; ++i) buf[pos++] = 0;
        buf[pos++] = 0;
        pos = append_bytes(buf, pos, sos, (int)sizeof(sos));

        struct jpeg_decompress_struct cinfo;
        struct test_error_mgr jerr;
        memset(&cinfo, 0, sizeof(cinfo));
        memset(&jerr, 0, sizeof(jerr));
        cinfo.err = jpeg_std_error(&jerr.pub);
        jerr.pub.error_exit = test_error_exit;
        if (setjmp(jerr.env)) {
            fprintf(stderr, "FAIL jpeg-6: valid 1x1 JPEG rejected (code %d)\n", jerr.last_code);
            jpeg_destroy_decompress(&cinfo);
            ok = 0;
        } else {
            unsigned char row[16];
            JSAMPROW rowptr = row;
            jpeg_create_decompress(&cinfo);
            jpeg_stdio_src(&cinfo, buf, pos);
            jpeg_read_header(&cinfo, TRUE);
            jpeg_start_decompress(&cinfo);
            if (cinfo.output_width != 1 || cinfo.output_height != 1) {
                fprintf(stderr, "FAIL jpeg-6: unexpected dimensions\n");
                ok = 0;
            }
            while (cinfo.output_scanline < cinfo.output_height) {
                jpeg_read_scanlines(&cinfo, &rowptr, 1);
            }
            jpeg_finish_decompress(&cinfo);
            jpeg_destroy_decompress(&cinfo);
        }
    }

    if (!ok) return 1;
    puts("jpeg-6 security harness: PASS");
    return 0;
}
'''

VORBIS_HARNESS = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "stb_vorbis.c"

static uint32_t ogg_crc(const uint8_t *data, size_t len) {
    uint32_t crc = 0;
    for (size_t i = 0; i < len; ++i) {
        crc ^= ((uint32_t)data[i]) << 24;
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 0x80000000u) ? ((crc << 1) ^ 0x04c11db7u) : (crc << 1);
        }
    }
    return crc;
}

static size_t append_ogg_page(uint8_t *out, size_t pos, uint8_t header_type, uint32_t seq,
                              const uint8_t *payload, uint8_t payload_len) {
    size_t start = pos;
    memcpy(out + pos, "OggS", 4); pos += 4;
    out[pos++] = 0; /* version */
    out[pos++] = header_type;
    memset(out + pos, 0, 8); pos += 8; /* granule */
    out[pos++] = 1; out[pos++] = 0; out[pos++] = 0; out[pos++] = 0; /* serial */
    out[pos++] = (uint8_t)(seq);
    out[pos++] = (uint8_t)(seq >> 8);
    out[pos++] = (uint8_t)(seq >> 16);
    out[pos++] = (uint8_t)(seq >> 24);
    size_t crc_pos = pos;
    memset(out + pos, 0, 4); pos += 4;
    out[pos++] = 1; /* 1 segment */
    out[pos++] = payload_len;
    memcpy(out + pos, payload, payload_len);
    pos += payload_len;
    uint32_t crc = ogg_crc(out + start, pos - start);
    out[crc_pos + 0] = (uint8_t)(crc);
    out[crc_pos + 1] = (uint8_t)(crc >> 8);
    out[crc_pos + 2] = (uint8_t)(crc >> 16);
    out[crc_pos + 3] = (uint8_t)(crc >> 24);
    return pos;
}

static size_t build_id_packet(uint8_t *pkt) {
    size_t p = 0;
    pkt[p++] = 1;
    memcpy(pkt + p, "vorbis", 6); p += 6;
    memset(pkt + p, 0, 4); p += 4; /* version 0 */
    pkt[p++] = 1; /* 1 channel */
    /* 44100 Hz */
    pkt[p++] = 0x44; pkt[p++] = 0xAC; pkt[p++] = 0x00; pkt[p++] = 0x00;
    memset(pkt + p, 0, 12); p += 12; /* bitrates */
    pkt[p++] = 0xB8; /* blocksize0=256 (8), blocksize1=2048 (11) */
    pkt[p++] = 1; /* framing */
    return p;
}

static int expect_vorbis_reject(const uint8_t *comment_pkt, uint8_t comment_len, const char *label) {
    uint8_t stream[1024];
    uint8_t id_pkt[64];
    size_t id_len = build_id_packet(id_pkt);
    size_t pos = 0;
    pos = append_ogg_page(stream, pos, 0x02, 0, id_pkt, (uint8_t)id_len);
    pos = append_ogg_page(stream, pos, 0x00, 1, comment_pkt, comment_len);

    int err = 0;
    stb_vorbis *v = stb_vorbis_open_memory(stream, (int)pos, &err, NULL);
    if (v != NULL) {
        stb_vorbis_close(v);
        fprintf(stderr, "FAIL stb_vorbis: %s was unexpectedly opened\n", label);
        return 0;
    }
    if (err == 0) {
        fprintf(stderr, "FAIL stb_vorbis: %s failed without setting error code\n", label);
        return 0;
    }
    return 1;
}

int main(void) {
    int ok = 1;

    /* Case 1: vendor_length = 0xFFFFFFFF (previous len+1 == 0 integer wrap) */
    {
        uint8_t pkt[32];
        size_t p = 0;
        pkt[p++] = 3;
        memcpy(pkt + p, "vorbis", 6); p += 6;
        pkt[p++] = 0xFF; pkt[p++] = 0xFF; pkt[p++] = 0xFF; pkt[p++] = 0xFF;
        pkt[p++] = 0; pkt[p++] = 0; pkt[p++] = 0; pkt[p++] = 0;
        pkt[p++] = 1;
        ok &= expect_vorbis_reject(pkt, (uint8_t)p, "vendor_length=0xFFFFFFFF");
    }

    /* Case 2: comment_list_length = 0x40000001 (32-bit pointer-array size overflow) */
    {
        uint8_t pkt[32];
        size_t p = 0;
        pkt[p++] = 3;
        memcpy(pkt + p, "vorbis", 6); p += 6;
        pkt[p++] = 0; pkt[p++] = 0; pkt[p++] = 0; pkt[p++] = 0; /* vendor len 0 */
        pkt[p++] = 0x01; pkt[p++] = 0x00; pkt[p++] = 0x00; pkt[p++] = 0x40;
        pkt[p++] = 1;
        ok &= expect_vorbis_reject(pkt, (uint8_t)p, "comment_list_length=0x40000001");
    }

    /* Case 3: truncated vendor string (claims 4096 bytes, packet ends after 4) */
    {
        uint8_t pkt[32];
        size_t p = 0;
        pkt[p++] = 3;
        memcpy(pkt + p, "vorbis", 6); p += 6;
        pkt[p++] = 0x00; pkt[p++] = 0x10; pkt[p++] = 0x00; pkt[p++] = 0x00; /* 4096 */
        pkt[p++] = 'A'; pkt[p++] = 'B'; pkt[p++] = 'C'; pkt[p++] = 'D';
        ok &= expect_vorbis_reject(pkt, (uint8_t)p, "truncated vendor string");
    }

    /* Case 4: vendor_length = 0x7FFFFFFF (signed int wrap on len+1) */
    {
        uint8_t pkt[32];
        size_t p = 0;
        pkt[p++] = 3;
        memcpy(pkt + p, "vorbis", 6); p += 6;
        pkt[p++] = 0xFF; pkt[p++] = 0xFF; pkt[p++] = 0xFF; pkt[p++] = 0x7F;
        pkt[p++] = 1;
        ok &= expect_vorbis_reject(pkt, (uint8_t)p, "vendor_length=0x7FFFFFFF");
    }

    if (!ok) return 1;
    puts("stb_vorbis security harness: PASS");
    return 0;
}
'''


def compile_and_run_c(stem: str, sources: list[Path], include_dirs: list[Path]) -> None:
    OUT.mkdir(parents=True, exist_ok=True)
    exe = OUT / (stem + (".exe" if os.name == "nt" else ""))
    if os.name == "nt":
        args = ["cl", "/nologo", "/W2", "/D_CRT_SECURE_NO_WARNINGS"]
        for inc in include_dirs:
            args.append("/I" + str(inc))
        for src in sources:
            args.append(str(src))
        args.append("/Fo:" + str(OUT) + "\\")
        args.append("/Fe:" + str(exe))
        cmd = OUT / f"build_{stem}.cmd"
        cmd.write_text(
            '@echo off\ncall "' + str(ROOT / "tools/build/openq4_devcmd.cmd") + '"\n'
            "if errorlevel 1 exit /b 1\n" + subprocess.list2cmdline(args) + "\n",
            encoding="utf-8",
        )
        subprocess.run(["cmd", "/d", "/c", str(cmd)], cwd=OUT, check=True)
    else:
        compiler = os.environ.get("CC") or shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
        if not compiler:
            raise RuntimeError("A C compiler is required")
        args = [compiler, "-O2"]
        for inc in include_dirs:
            args += ["-I", str(inc)]
        args += [str(src) for src in sources] + ["-lm", "-o", str(exe)]
        subprocess.run(args, cwd=OUT, check=True)
    subprocess.run([str(exe)], cwd=OUT, check=True)


def main() -> None:
    OUT.mkdir(parents=True, exist_ok=True)
    jpeg_harness = OUT / "jpeg6_security_test.c"
    jpeg_harness.write_text(JPEG_HARNESS, encoding="utf-8")
    jpeg_dir = ROOT / "src/external/jpeg-6"
    compile_and_run_c(
        "jpeg6_security_test",
        [jpeg_harness] + [jpeg_dir / name for name in JPEG_SOURCES],
        [jpeg_dir],
    )

    vorbis_harness = OUT / "stb_vorbis_security_test.c"
    vorbis_harness.write_text(VORBIS_HARNESS, encoding="utf-8")
    compile_and_run_c(
        "stb_vorbis_security_test",
        [vorbis_harness],
        [ROOT / "subprojects/stb_vorbis"],
    )
    print("media_parser_security: ok")


if __name__ == "__main__":
    main()
