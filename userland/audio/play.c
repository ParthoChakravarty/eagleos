/*
 * EagleOS v0.19.0-19.1 Audio Utility (/bin/play)
 * Usage:
 *   play --chime                Play EagleOS startup chord on /dev/audio
 *   play --beep [hz] [ms]       Play a clean sine tone (default 440 Hz, 350 ms)
 *   play <file.wav>             Play RIFF/WAVE PCM (8/16-bit, mono/stereo, any sample rate)
 *   play --vol <0..100>         Set master HDA volume
 *   play --mute | --unmute      Mute or unmute master output
 *   play --route <auto|spk|hp|both>  Select speaker/headphone output routing
 */
#include <eagleos/syscall.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define OUT_RATE 48000U
#define PI_F     3.14159265358979323846

static volatile sig_atomic_t g_stop = 0;

static void on_sigint(int sig)
{
    (void)sig;
    g_stop = 1;
}

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool write_all_pcm(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0U;
    while (off < len && !g_stop) {
        ssize_t n = write(fd, p + off, len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            break;
        } else {
            return false;
        }
    }
    return !g_stop;
}

static int play_tone(int fd, double freq_hz, int ms)
{
    if (freq_hz < 40.0) { freq_hz = 40.0; }
    if (freq_hz > 12000.0) { freq_hz = 12000.0; }
    if (ms < 20) { ms = 20; }
    if (ms > 10000) { ms = 10000; }

    size_t total_frames = ((size_t)OUT_RATE * (size_t)ms) / 1000U;
    size_t fade = (total_frames < 960U) ? (total_frames / 4U) : 480U;
    int16_t chunk[1024]; /* 512 stereo frames */

    size_t done = 0U;
    while (done < total_frames && !g_stop) {
        size_t n = total_frames - done;
        if (n > 512U) { n = 512U; }
        for (size_t i = 0U; i < n; i++) {
            size_t t = done + i;
            double env = 1.0;
            if (fade > 0U && t < fade) { env = (double)t / (double)fade; }
            else if (fade > 0U && t + fade > total_frames) {
                env = (double)(total_frames - t) / (double)fade;
            }
            double s = sin(2.0 * PI_F * freq_hz * (double)t / (double)OUT_RATE);
            int16_t v = (int16_t)(s * env * 14000.0);
            chunk[i * 2U]     = v;
            chunk[i * 2U + 1] = v;
        }
        if (!write_all_pcm(fd, chunk, n * 4U)) { break; }
        done += n;
    }
    (void)ioctl(fd, g_stop ? EAGLEOS_AUDIO_FLUSH : EAGLEOS_AUDIO_DRAIN, NULL);
    return 0;
}

static int play_chime(int fd)
{
    /* Warm EagleOS C-major9 startup arpeggio (C5 -> E5 -> G5 -> D6) */
    static const double freqs[4] = { 523.25, 659.25, 783.99, 1174.66 };
    static const double starts[4] = { 0.00, 0.11, 0.22, 0.34 };
    const size_t total_frames = (OUT_RATE * 115U) / 100U; /* 1.15 s */

    int16_t chunk[1024];
    size_t done = 0U;
    while (done < total_frames && !g_stop) {
        size_t n = total_frames - done;
        if (n > 512U) { n = 512U; }
        for (size_t i = 0U; i < n; i++) {
            double sec = (double)(done + i) / (double)OUT_RATE;
            double mix = 0.0;
            for (int k = 0; k < 4; k++) {
                double dt = sec - starts[k];
                if (dt < 0.0) { continue; }
                double attack = (dt < 0.015) ? (dt / 0.015) : 1.0;
                double decay  = exp(-dt * 4.2);
                double wave   = sin(2.0 * PI_F * freqs[k] * dt)
                              + 0.22 * sin(4.0 * PI_F * freqs[k] * dt);
                mix += wave * attack * decay;
            }
            if (mix > 1.8) { mix = 1.8; }
            if (mix < -1.8) { mix = -1.8; }
            int16_t v = (int16_t)(mix * 8500.0);
            chunk[i * 2U]     = v;
            chunk[i * 2U + 1] = v;
        }
        if (!write_all_pcm(fd, chunk, n * 4U)) { break; }
        done += n;
    }
    (void)ioctl(fd, g_stop ? EAGLEOS_AUDIO_FLUSH : EAGLEOS_AUDIO_DRAIN, NULL);
    return 0;
}

static int play_wav_file(int afd, const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "play: cannot open '%s': %s\n", path, strerror(errno));
        return 1;
    }

    uint8_t riff[12];
    if (fread(riff, 1U, 12U, fp) != 12U ||
        memcmp(riff, "RIFF", 4U) != 0 || memcmp(riff + 8, "WAVE", 4U) != 0) {
        fprintf(stderr, "play: '%s' is not a valid RIFF/WAVE file\n", path);
        fclose(fp);
        return 1;
    }

    uint16_t audio_fmt = 0U, channels = 0U, bits = 0U;
    uint32_t sample_rate = 0U, data_bytes = 0U;
    bool got_fmt = false, got_data = false;

    uint8_t chdr[8];
    while (fread(chdr, 1U, 8U, fp) == 8U) {
        uint32_t csz = rd_le32(chdr + 4);
        if (memcmp(chdr, "fmt ", 4U) == 0 && csz >= 16U) {
            uint8_t fmt[16];
            if (fread(fmt, 1U, 16U, fp) != 16U) { break; }
            audio_fmt   = rd_le16(fmt + 0);
            channels    = rd_le16(fmt + 2);
            sample_rate = rd_le32(fmt + 4);
            bits        = rd_le16(fmt + 14);
            got_fmt = true;
            if (csz > 16U) { (void)fseek(fp, (long)(csz - 16U), SEEK_CUR); }
        } else if (memcmp(chdr, "data", 4U) == 0) {
            data_bytes = csz;
            got_data = true;
            break;
        } else {
            long skip = (long)csz + ((csz & 1U) ? 1L : 0L);
            if (fseek(fp, skip, SEEK_CUR) != 0) { break; }
        }
    }

    if (!got_fmt || !got_data || audio_fmt != 1U ||
        (channels != 1U && channels != 2U) || (bits != 8U && bits != 16U) ||
        sample_rate < 4000U || sample_rate > 192000U) {
        fprintf(stderr, "play: unsupported WAV format (fmt=%u ch=%u bits=%u rate=%u)\n",
                audio_fmt, channels, bits, sample_rate);
        fclose(fp);
        return 1;
    }

    uint32_t frame_bytes = (uint32_t)channels * (uint32_t)(bits / 8U);
    uint32_t in_frames_total = data_bytes / frame_bytes;
    printf("Playing %s (%u Hz, %u-bit, %s, %.2fs)\n",
           path, sample_rate, bits, (channels == 2U) ? "stereo" : "mono",
           (double)in_frames_total / (double)sample_rate);

    /* Fast path: native 48 kHz 16-bit stereo streams straight to /dev/audio */
    if (sample_rate == OUT_RATE && channels == 2U && bits == 16U) {
        uint8_t buf[4096];
        uint32_t rem = data_bytes;
        while (rem > 0U && !g_stop) {
            size_t want = (rem > sizeof(buf)) ? sizeof(buf) : (size_t)rem;
            size_t got = fread(buf, 1U, want, fp);
            if (got == 0U) { break; }
            if (!write_all_pcm(afd, buf, got & ~3U)) { break; }
            rem -= (uint32_t)got;
        }
    } else {
        /* Read PCM & linearly resample to 48 kHz 16-bit stereo */
        if (data_bytes > 16U * 1024U * 1024U) { data_bytes = 16U * 1024U * 1024U; }
        uint8_t *raw = (uint8_t *)malloc(data_bytes);
        if (!raw) { fclose(fp); return 1; }
        size_t got_bytes = fread(raw, 1U, data_bytes, fp);
        uint32_t n_in = (uint32_t)(got_bytes / frame_bytes);

        if (n_in > 0U) {
            uint64_t n_out = ((uint64_t)n_in * OUT_RATE) / sample_rate;
            int16_t out_chunk[1024];
            uint64_t pos = 0ULL;
            while (pos < n_out && !g_stop) {
                size_t cnt = (n_out - pos > 512ULL) ? 512U : (size_t)(n_out - pos);
                for (size_t i = 0U; i < cnt; i++) {
                    uint64_t src_idx = ((pos + i) * sample_rate) / OUT_RATE;
                    if (src_idx >= n_in) { src_idx = n_in - 1U; }
                    const uint8_t *f = raw + src_idx * frame_bytes;
                    int16_t l = 0, r = 0;
                    if (bits == 16U) {
                        l = (int16_t)rd_le16(f);
                        r = (channels == 2U) ? (int16_t)rd_le16(f + 2) : l;
                    } else {
                        l = (int16_t)(((int)f[0] - 128) << 8);
                        r = (channels == 2U) ? (int16_t)(((int)f[1] - 128) << 8) : l;
                    }
                    out_chunk[i * 2U]     = l;
                    out_chunk[i * 2U + 1] = r;
                }
                if (!write_all_pcm(afd, out_chunk, cnt * 4U)) { break; }
                pos += cnt;
            }
        }
        free(raw);
    }

    fclose(fp);
    (void)ioctl(afd, g_stop ? EAGLEOS_AUDIO_FLUSH : EAGLEOS_AUDIO_DRAIN, NULL);
    return 0;
}

int main(int argc, char **argv)
{
    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);

    int afd = open("/dev/audio", O_RDWR);
    if (afd < 0) {
        fprintf(stderr, "play: cannot open /dev/audio (%s)\n", strerror(errno));
        return 1;
    }

    struct eagleos_audio_info info;
    memset(&info, 0, sizeof(info));
    if (ioctl(afd, EAGLEOS_AUDIO_GET_INFO, &info) != 0 || !info.online) {
        fprintf(stderr, "play: Intel HDA audio device is not online\n");
        close(afd);
        return 1;
    }

    if (argc < 2 || strcmp(argv[1], "--chime") == 0) {
        int rc = play_chime(afd);
        close(afd);
        return rc;
    }

    if (strcmp(argv[1], "--beep") == 0) {
        double hz = (argc >= 3) ? atof(argv[2]) : 440.0;
        int ms    = (argc >= 4) ? atoi(argv[3]) : 350;
        int rc = play_tone(afd, hz, ms);
        close(afd);
        return rc;
    }

    if (strcmp(argv[1], "--vol") == 0 && argc >= 3) {
        int v = atoi(argv[2]);
        if (v < 0) { v = 0; }
        if (v > 100) { v = 100; }
        struct eagleos_audio_vol vc = { (uint8_t)v, 0U, 0xFFU, 0U };
        (void)ioctl(afd, EAGLEOS_AUDIO_SET_VOL, &vc);
        printf("Audio volume set to %d%%\n", v);
        close(afd);
        return 0;
    }

    if (strcmp(argv[1], "--mute") == 0 || strcmp(argv[1], "--unmute") == 0) {
        uint8_t m = (strcmp(argv[1], "--mute") == 0) ? 1U : 0U;
        struct eagleos_audio_vol vc = { info.volume, m, 0xFFU, 0U };
        (void)ioctl(afd, EAGLEOS_AUDIO_SET_VOL, &vc);
        printf("Audio %s\n", m ? "muted" : "unmuted");
        close(afd);
        return 0;
    }

    if (strcmp(argv[1], "--route") == 0 && argc >= 3) {
        uint8_t rm = EAGLEOS_AUDIO_ROUTE_AUTO;
        if (strcmp(argv[2], "spk") == 0)       { rm = EAGLEOS_AUDIO_ROUTE_SPEAKER; }
        else if (strcmp(argv[2], "hp") == 0)   { rm = EAGLEOS_AUDIO_ROUTE_HP; }
        else if (strcmp(argv[2], "both") == 0) { rm = EAGLEOS_AUDIO_ROUTE_BOTH; }
        struct eagleos_audio_vol vc = { info.volume, info.muted, rm, 0U };
        (void)ioctl(afd, EAGLEOS_AUDIO_SET_VOL, &vc);
        printf("Audio output route updated (%s)\n", argv[2]);
        close(afd);
        return 0;
    }

    int rc = play_wav_file(afd, argv[1]);
    close(afd);
    return rc;
}
