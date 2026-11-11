// Hardware test of the speaker on our kernel (t20-codec's DAC, through the
// AIC and /dev/dsp): play a sine tone, or a file of raw 16-bit little-endian
// mono samples. With the microphone open elsewhere (uvcd) the rate must be
// the microphone's, 16000: the codec has one sample rate.
//   audioplay tone [hz] [seconds] [amplitude 0..1] [rate]
//   audioplay file.raw [rate]
// Build: zig cc -target mipsel-linux-musleabihf -mcpu=mips32r2 -Os
//   -static -o audioplay capture/audioplay.c

#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/soundcard.h>
#include <unistd.h>

static int write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n <= 0) {
            perror("write");
            return -1;
        }
        p += n;
        len -= n;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr,
                "usage: %s tone [hz] [seconds] [amplitude 0..1] [rate]\n"
                "       %s file.raw [rate]\n",
                argv[0], argv[0]);
        return 2;
    }
    int tone = !strcmp(argv[1], "tone");
    double hz = tone && argc > 2 ? atof(argv[2]) : 1000;
    double seconds = tone && argc > 3 ? atof(argv[3]) : 2;
    double amplitude = tone && argc > 4 ? atof(argv[4]) : 0.25;
    int want = tone ? (argc > 5 ? atoi(argv[5]) : 16000) : (argc > 2 ? atoi(argv[2]) : 16000);
    if (amplitude < 0) amplitude = 0;
    if (amplitude > 1) amplitude = 1;

    FILE *in = NULL;
    if (!tone && !(in = fopen(argv[1], "rb"))) {
        perror(argv[1]);
        return 1;
    }
    int fd = open("/dev/dsp", O_WRONLY);
    if (fd < 0) {
        perror("/dev/dsp");
        return 1;
    }
    int fmt = AFMT_S16_LE, channels = 1, rate = want;
    if (ioctl(fd, SNDCTL_DSP_SETFMT, &fmt) < 0 || ioctl(fd, SNDCTL_DSP_CHANNELS, &channels) < 0 ||
        ioctl(fd, SNDCTL_DSP_SPEED, &rate) < 0) {
        perror("/dev/dsp setup");
        return 1;
    }
    printf("%d Hz, %d channels, format %#x\n", rate, channels, fmt);
    if (fmt != AFMT_S16_LE || channels != 1) {
        fprintf(stderr, "not 16-bit mono\n");
        return 1;
    }

    int16_t buf[1024];
    if (tone) {
        // 10 ms ramps at both ends: no click of our own
        long total = (long)(seconds * rate), ramp = rate / 100;
        printf("tone %.0f Hz, %.1f s, amplitude %.2f\n", hz, seconds, amplitude);
        for (long i = 0; i < total;) {
            int n = 0;
            for (; n < 1024 && i < total; n++, i++) {
                double a = amplitude;
                if (i < ramp) a *= (double)i / ramp;
                if (total - i < ramp) a *= (double)(total - i) / ramp;
                buf[n] = (int16_t)lrint(a * 32767 * sin(2 * M_PI * hz * i / rate));
            }
            if (write_all(fd, buf, n * 2) < 0) return 1;
        }
    } else {
        size_t n;
        while ((n = fread(buf, 2, 1024, in)) > 0)
            if (write_all(fd, buf, n * 2) < 0) return 1;
        fclose(in);
    }
    // Plays out what is still queued
    close(fd);
    return 0;
}
