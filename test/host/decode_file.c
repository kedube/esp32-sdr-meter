/* SPDX-License-Identifier: Apache-2.0
 * Decode a recording and print one JSON object per message. Either
 * - raw Airspy USB data (12-bit packed), as written by `airspy_rx -p 1 -t 5 ...` or by
 *   tools/iq_to_airspy.py:  decode_file FILE [adc_rate]
 * - or what an RTL-SDR sends at 2.4 MS/s, as written by `rtl_sdr -s 2400000 ...`:
 *   decode_file FILE.cu8 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "amr_decoder.h"

static void on_message(const amr_message_t *m, void *ctx)
{
    (void)ctx;
    printf("{\"protocol\":\"%s\",\"id\":%u,\"type\":%u,\"consumption\":%u,\"tamper\":%u,"
           "\"leak\":%u,\"leak_now\":%u,\"backflow\":%u,\"no_use\":%u,\"snr_db\":%.1f}\n",
           amr_protocol_name(m->protocol), m->id, m->type, m->consumption, m->tamper,
           m->leak, m->leak_now, m->backflow, m->no_use, m->snr_db);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s FILE [adc_rate]\n", argv[0]);
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        perror(argv[1]);
        return 1;
    }
    const char *ending = strrchr(argv[1], '.');
    const bool iq8 = ending && !strcmp(ending, ".cu8");
    uint32_t rate = argc > 2 ? (uint32_t)strtoul(argv[2], NULL, 0) : iq8 ? AMR_IQ8_RATE : 6000000u;
    amr_decoder_t *d = amr_decoder_init(malloc(amr_decoder_size()), rate, iq8 ? AMR_FORMAT_IQ8 : AMR_FORMAT_PACKED12,
                                        on_message, NULL);
    if (!d) {
        fprintf(stderr, "unsupported rate %u\n", rate);
        return 1;
    }
    static uint32_t buf[18432 / 4];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        amr_decoder_process(d, buf, iq8 ? n - n % AMR_IQ8_GROUP : n);
    }
    /* Flush packets that end near the end of the file. */
    for (size_t i = 0; i < sizeof(buf) / 4; i += 3) {
        buf[i] = 0x80080080; buf[i + 1] = 0x08008008; buf[i + 2] = 0x00800800;
    }
    if (iq8) {
        memset(buf, 127, sizeof(buf));
    }
    for (int i = 0; i < 40; i++) {
        amr_decoder_process(d, buf, sizeof(buf));
    }
    amr_stats_t s;
    amr_decoder_get_stats(d, &s);
    fprintf(stderr, "samples=%llu candidates=%u level=%.1f dBFS clip=%.2f%%\n",
            (unsigned long long)s.samples, s.candidates, s.level_dbfs, s.clip_percent);
    fclose(f);
    return 0;
}
