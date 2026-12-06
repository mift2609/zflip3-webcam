#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Convert a stream of V4L2 10-bit packed Bayer frames (pgAA / pBAA) to grey8 or
 * half-resolution RGB24, with the little image processing this box can afford.
 *
 * Usage: unpack10 [width height bytesperline [out.rgb|-] [pattern|gray]]
 * Defaults: 2104 1560 2640 - gray   (Z Flip3 rear main imx258, /dev/video4)
 * Patterns: bggr grbg rggb gbrg (row0 then row1), or "gray".
 * Env: BL black level in 8-bit units (default 14)
 *      AVG frames averaged per output frame (default 2; 1 = off)
 *      GAMMA inverse gamma (default 1.8)
 *
 * Input rows are bpl bytes (row padding skipped). Each 2x2 Bayer block holds one
 * R, two G and one B sample, so a block average is a true RGB pixel at half
 * resolution: 4 lookups instead of a bilinear kernel, and 4x less data for the
 * MJPEG encoder. Frames are consumed until EOF, so the V4L2 pipe is never
 * restarted per frame (a restart costs ~1.1 s). OUT receives frame 0 only. */

static int cfa[2][2];   /* 0=R 1=G 2=B */
static int color, w, h, bpl, ow, oh, avg_n, black, rot, sat = 110;
static unsigned int hist[3][64];
static double inv_gamma = 1.8;
static size_t row_in;
static unsigned char *in, *rows, *rgb;
static uint16_t *acc;
static FILE *dump;
static unsigned char lut[3][256];
static double gain[3] = { 1.5, 1.0, 1.7 };   /* R G B, refined per frame (grey-world) */

static void build_lut(void)
{
    for (int c = 0; c < 3; c++) {
        for (int i = 0; i < 256; i++) {
            double v = i * gain[c] / 255.0;
            if (v > 1.0) v = 1.0;
            lut[c][i] = (unsigned char)(255.0 * pow(v, 1.0 / inv_gamma) + 0.5);
        }
    }
}

static void parse_pattern(const char *s)
{
    for (int i = 0; i < 4; i++)
        cfa[i / 2][i % 2] = s[i] == 'r' ? 0 : s[i] == 'b' ? 2 : 1;
}

/* Read one padded Bayer row and unpack it to 8-bit samples. Returns 0 on EOF. */
static int read_row(unsigned char *dst)
{
    static unsigned char pad[64];
    if (fread(in, 1, row_in, stdin) != row_in)
        return 0;
    for (int x = 0; x < w; x += 4) {
        const unsigned char *b = in + (size_t)x * 5 / 4;
        /* MIPI RAW10: four 8-bit high parts, then one byte holding the four
         * 2-bit low parts. Taking the low bits from the neighbouring byte
         * instead yields a period-4 pattern that masquerades as noise. */
        unsigned int low = b[4];
        dst[x]     = (unsigned char)((b[0] << 2 | ((low >> 6) & 3)) >> 2);
        dst[x + 1] = (unsigned char)((b[1] << 2 | ((low >> 4) & 3)) >> 2);
        dst[x + 2] = (unsigned char)((b[2] << 2 | ((low >> 2) & 3)) >> 2);
        dst[x + 3] = (unsigned char)((b[3] << 2 | (low & 3)) >> 2);
    }
    size_t skip = (size_t)bpl - row_in;
    while (skip > 0) {
        size_t n = skip > sizeof(pad) ? sizeof(pad) : skip;
        if (fread(pad, 1, n, stdin) != n)
            return 0;
        skip -= n;
    }
    return 1;
}

static void write_out(const unsigned char *buf, size_t len)
{
    fwrite(buf, 1, len, stdout);
    if (dump)
        fwrite(buf, 1, len, dump);
}

/* Black-level removal: sensors do not swing to 0, and leaving the pedestal in
 * eats the low end of an already dark frame. */
static unsigned char scale(uint16_t v)
{
    int x = (int)(v / (unsigned)avg_n) - black;
    if (x <= 0)
        return 0;
    x = x * 255 / (255 - black);
    return (unsigned char)(x > 255 ? 255 : x);
}

/* One output frame; returns 0 when the input stream ends. */
static int frame(void)
{
    if (!color) {
        for (int y = 0; y < h; y++) {
            if (!read_row(in))
                return 0;
            write_out(in, (size_t)w);
        }
        return 1;
    }

    /* Average AVG input frames: at this exposure a single frame is mostly shot
     * noise, so temporal averaging is the cheapest real denoise available. */
    for (int f = 0; f < avg_n; f++) {
        for (int y = 0; y < h; y++) {
            uint16_t *a = acc + (size_t)y * w;
            if (!read_row(in))
                return 0;
            for (int x = 0; x < w; x++)
                a[x] += in[x];
        }
    }

    build_lut();
    double sum[3] = { 0, 0, 0 };
    double cnt = 0;
    memset(hist, 0, sizeof(hist));
    for (int j = 0; j < oh; j++) {
        unsigned char *r0 = rows, *r1 = rows + w;
        /* 180 deg rotation is done at 2x2-block granularity: flipping whole
         * blocks keeps the even/odd CFA parity intact, a per-pixel mirror would
         * swap R and B. The sensor's own flip controls cannot be used - changing
         * them makes camss refuse to start the pipeline (-32). */
        int jj = rot ? oh - 1 - j : j;
        const uint16_t *a0 = acc + (size_t)(2 * jj) * w;
        const uint16_t *a1 = acc + (size_t)(2 * jj + 1) * w;
        if (rot) {
            for (int i = 0; i < ow; i++) {
                int s = 2 * (ow - 1 - i);
                r0[2 * i] = scale(a0[s]);
                r0[2 * i + 1] = scale(a0[s + 1]);
                r1[2 * i] = scale(a1[s]);
                r1[2 * i + 1] = scale(a1[s + 1]);
            }
        } else {
            for (int x = 0; x < w; x++) {
                r0[x] = scale(a0[x]);
                r1[x] = scale(a1[x]);
            }
        }
        for (int i = 0; i < ow; i++) {
            int x = 2 * i + (2 * i + 1 >= w ? -1 : 0);
            unsigned int s[3] = { 0, 0, 0 };
            int n[3] = { 0, 0, 0 };
            for (int k = 0; k < 2; k++) {
                for (int m = 0; m < 2; m++) {
                    int c = cfa[k][(x + m) & 1];
                    s[c] += (k ? r1 : r0)[x + m];
                    n[c]++;
                }
            }
            unsigned char v[3];
            for (int c = 0; c < 3; c++) {
                v[c] = lut[c][(unsigned char)(s[c] / n[c])];
                hist[c][v[c] >> 2]++;
                sum[c] += v[c];         /* statistics in the linear domain */
            }
            int l = (v[0] * 77 + v[1] * 151 + v[2] * 28) >> 8;   /* luma */
            for (int c = 0; c < 3; c++) {
                int d = (v[c] - l) * sat / 100 + l;
                rgb[i * 3 + c] = (unsigned char)(d < 0 ? 0 : d > 255 ? 255 : d);
            }
            cnt++;
        }
        write_out(rgb, (size_t)ow * 3);
    }
    /* White balance: grey-world alone is dragged around by large coloured
     * surfaces (a green wall turns every skin tone sickly), pure white-patch
     * overshoots on point-lit scenes. Blend both: the grey world keeps overall
     * exposure sane, the top-5% patch pulls real highlights towards grey.
     * Green is the reference: Bayer green has the least noise. */
    if (cnt > 0 && sum[1] > 0) {
        double wh[3] = { 255, 255, 255 };
        for (int c = 0; c < 3; c++) {
            unsigned int tot = 0, cut, acc = 0;
            for (int b = 0; b < 64; b++)
                tot += hist[c][b];
            if (!tot)
                continue;
            cut = tot - tot / 20;               /* 95th percentile */
            for (int b = 0; b < 64; b++) {
                acc += hist[c][b];
                if (acc >= cut) {
                    wh[c] = b * 4 + 2;
                    break;
                }
            }
        }
        double target[3];
        for (int c = 0; c < 3; c++) {
            double gw = sum[1] / (sum[c] ? sum[c] : 1);
            double wp = wh[1] / (wh[c] ? wh[c] : 1);
            target[c] = 0.55 * gw + 0.45 * wp;
        }
        target[1] = 1.0;
        for (int c = 0; c < 3; c++) {
            double t = target[c] < 0.7 ? 0.7 : target[c] > 4.0 ? 4.0 : target[c];
            gain[c] = 0.85 * gain[c] + 0.15 * t;
            if (gain[c] < 0.7) gain[c] = 0.7;
            if (gain[c] > 4.0) gain[c] = 4.0;
        }
    }
    memset(acc, 0, (size_t)w * h * sizeof(uint16_t));
    return 1;
}

static int env_int(const char *name, int def)
{
    const char *s = getenv(name);
    return s ? atoi(s) : def;
}

int main(int argc, char **argv)
{
    w = 2104; h = 1560; bpl = 2640;
    if (argc > 1) w = atoi(argv[1]);
    if (argc > 2) h = atoi(argv[2]);
    if (argc > 3) bpl = atoi(argv[3]);
    const char *out_path = argc > 4 && strcmp(argv[4], "-") ? argv[4] : NULL;
    const char *pat = argc > 5 ? argv[5] : "gray";
    if (w <= 0 || h <= 0 || bpl < w * 5 / 4) return 2;

    color = strcmp(pat, "gray") != 0;
    if (color) parse_pattern(pat);
    row_in = (size_t)w * 5 / 4;
    ow = color ? w / 2 : w;
    oh = color ? h / 2 : h;

    black = env_int("BL", 16);
    if (black < 0) black = 0;
    if (black > 200) black = 200;
    avg_n = env_int("AVG", 2);
    if (avg_n < 1) avg_n = 1;
    if (avg_n > 16) avg_n = 16;
    rot = env_int("ROT", 0) == 180 ? 1 : 0;
    {
        const char *g = getenv("GAMMA");
        double d = g ? atof(g) : 1.8;
        if (d >= 0.5 && d <= 4.0) inv_gamma = d;
    }

    in = malloc(row_in);
    rows = malloc((size_t)w * 2);
    rgb = malloc((size_t)ow * 3);
    if (color) acc = calloc((size_t)w * h, sizeof(uint16_t));
    if (!in || !rows || !rgb || (color && !acc)) return 3;
    dump = out_path ? fopen(out_path, "wb") : NULL;

    static unsigned char ibuf[65536], obuf[65536];
    setvbuf(stdin, (char *)ibuf, _IOFBF, sizeof(ibuf));
    setvbuf(stdout, (char *)obuf, _IOFBF, sizeof(obuf));

    while (frame()) {
        if (dump) {                     /* keep frame 0 only */
            fclose(dump);
            dump = NULL;
        }
    }

    fflush(stdout);
    if (dump) fclose(dump);
    free(in);
    free(rows);
    free(rgb);
    free(acc);
    return 0;
}
