// Compares two 48000 Hz stereo WAV files of the same run: what the native engine mixed (replay) and what the emulated sound chip
// put out (PS2_DUMP_AUDIO). Both must start at the same moment (replay --t0); a remaining offset is searched for per scene.
//
//   compare native.wav chip.wav [--scene NAME:FROM:TO]... [--search MS] [--table FROM:TO]
//
// Per scene (seconds of the chip file), after moving the native sound by the lag that fits best:
//   lag       how many samples the native sound is late (+) or early (-), and how that lag moves across the scene, second by
//             second (a wrong pitch or a drifting stream shows as a lag that walks)
//   r         sample-by-sample correlation, left and right (1 = the same wave form)
//   level     RMS of both in dBFS and the difference
//   differ    samples that are not the same number, and the largest difference, with the place of it
//   residual  energy of (chip - native) against the chip's, in dB (-infinity = identical)
//   envelope  correlation of the loudness curves (RMS per 10 ms), which does not care about phase
//   holes     50 ms windows where the chip is audible and the native sound is more than 12 dB quieter (a missing voice), "extra"
//             the other way round (a voice that should have stopped), with the first places
//   clicks    sample-to-sample jumps above 12000 in each file
// --table prints r and the level difference for every second of a range.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

struct Wav {
    std::vector<std::int16_t> s;  // interleaved
    std::size_t frames = 0;
};

bool load(const char *path, Wav &w) {
    std::FILE *f = std::fopen(path, "rb");
    if (!f) return false;
    std::uint8_t h[44];
    if (std::fread(h, 1, 44, f) != 44 || std::memcmp(h, "RIFF", 4) != 0) {
        std::fclose(f);
        return false;
    }
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f) - 44;
    std::fseek(f, 44, SEEK_SET);
    w.frames = static_cast<std::size_t>(size) / 4;
    w.s.resize(w.frames * 2);
    const std::size_t got = std::fread(w.s.data(), 4, w.frames, f);
    std::fclose(f);
    return got == w.frames;
}

double sample(const Wav &w, long long frame, int ch) { return frame < 0 || frame >= static_cast<long long>(w.frames) ? 0.0 : w.s[frame * 2 + ch]; }

// Pearson correlation of a[from+lag ..] against b[from ..] over n frames, channel ch (2 = both added)
double corr(const Wav &a, const Wav &b, long long from, long long n, long long lag, int ch, int stride = 1) {
    double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
    long long count = 0;
    for (long long i = 0; i < n; i += stride) {
        const double x = ch == 2 ? sample(a, from + i + lag, 0) + sample(a, from + i + lag, 1) : sample(a, from + i + lag, ch);
        const double y = ch == 2 ? sample(b, from + i, 0) + sample(b, from + i, 1) : sample(b, from + i, ch);
        sa += x; sb += y; saa += x * x; sbb += y * y; sab += x * y;
        ++count;
    }
    if (!count) return 0;
    const double va = saa - sa * sa / count, vb = sbb - sb * sb / count;
    return va > 0 && vb > 0 ? (sab - sa * sb / count) / std::sqrt(va * vb) : 0;
}

double rms(const Wav &w, long long from, long long n) {
    double sum = 0;
    for (long long i = 0; i < n; ++i) sum += sample(w, from + i, 0) * sample(w, from + i, 0) + sample(w, from + i, 1) * sample(w, from + i, 1);
    return n > 0 ? std::sqrt(sum / (2.0 * n)) : 0;
}
double db(double v) { return v > 0 ? 20.0 * std::log10(v / 32768.0) : -120.0; }

// boxcar-decimated mono, for the coarse lag search
std::vector<float> coarse(const Wav &w, long long from, long long n, int k) {
    std::vector<float> out(static_cast<std::size_t>(std::max<long long>(n / k, 0)));
    for (std::size_t i = 0; i < out.size(); ++i) {
        double sum = 0;
        for (int j = 0; j < k; ++j) sum += sample(w, from + static_cast<long long>(i) * k + j, 0) + sample(w, from + static_cast<long long>(i) * k + j, 1);
        out[i] = static_cast<float>(sum / k);
    }
    return out;
}

long long best_lag(const Wav &native, const Wav &chip, long long from, long long n, long long search, double *found = nullptr) {
    constexpr int k = 8;
    const long long reach = search / k + 1;
    const std::vector<float> c = coarse(chip, from, n, k), a = coarse(native, from - reach * k, n + 2 * reach * k, k);
    double best = -2;
    long long lag = 0;
    for (long long l = -reach; l <= reach; ++l) {
        double sab = 0, saa = 0, sbb = 0;
        for (std::size_t i = 0; i < c.size(); ++i) {
            const double x = a[i + static_cast<std::size_t>(l + reach)], y = c[i];
            sab += x * y; saa += x * x; sbb += y * y;
        }
        const double r = saa > 0 && sbb > 0 ? sab / std::sqrt(saa * sbb) : 0;
        if (r > best) best = r, lag = l * k;
    }
    double fine = -2;
    long long at = lag;
    const int stride = n > 48000 * 4 ? 3 : 1;
    for (long long l = lag - 12; l <= lag + 12; ++l) {
        const double r = corr(native, chip, from, n, l, 2, stride);
        if (r > fine) fine = r, at = l;
    }
    if (found) *found = fine;
    return at;
}

struct Scene {
    std::string name;
    double from, to;
};

void report(const Wav &native, const Wav &chip, const Scene &sc, long long search) {
    const long long from = static_cast<long long>(sc.from * 48000), n = static_cast<long long>((sc.to - sc.from) * 48000);
    const long long lag = best_lag(native, chip, from, n, search);
    const double rl = corr(native, chip, from, n, lag, 0), rr = corr(native, chip, from, n, lag, 1);
    const double ra = rms(native, from + lag, n), rc = rms(chip, from, n);
    double err = 0, ref = 0, most = 0;
    long long differ = 0, most_at = 0;
    for (long long i = 0; i < n; ++i)
        for (int ch = 0; ch < 2; ++ch) {
            const double d = sample(chip, from + i, ch) - sample(native, from + i + lag, ch);
            if (d != 0) ++differ;
            if (std::fabs(d) > most) most = std::fabs(d), most_at = i;
            err += d * d;
            ref += sample(chip, from + i, ch) * sample(chip, from + i, ch);
        }
    // loudness curves
    const long long w10 = 480, windows = n / w10;
    std::vector<double> ea(static_cast<std::size_t>(windows)), ec(static_cast<std::size_t>(windows));
    for (long long i = 0; i < windows; ++i) {
        ea[static_cast<std::size_t>(i)] = rms(native, from + lag + i * w10, w10);
        ec[static_cast<std::size_t>(i)] = rms(chip, from + i * w10, w10);
    }
    double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
    for (long long i = 0; i < windows; ++i) {
        const double x = ea[static_cast<std::size_t>(i)], y = ec[static_cast<std::size_t>(i)];
        sa += x; sb += y; saa += x * x; sbb += y * y; sab += x * y;
    }
    const double va = saa - sa * sa / windows, vb = sbb - sb * sb / windows;
    const double env = va > 0 && vb > 0 ? (sab - sa * sb / windows) / std::sqrt(va * vb) : 0;
    // holes and extras, 50 ms windows
    int holes = 0, extras = 0, audible = 0;
    std::string where_holes, where_extras;
    for (long long i = 0; i + 2400 <= n; i += 2400) {
        const double a = rms(native, from + lag + i, 2400), c = rms(chip, from + i, 2400);
        char at[32];
        std::snprintf(at, sizeof at, " %.2f", sc.from + static_cast<double>(i) / 48000.0);
        if (c > 150) ++audible;
        if (c > 150 && a < c / 4) {
            if (holes++ < 6) where_holes += at;
        } else if (a > 150 && c < a / 4) {
            if (extras++ < 6) where_extras += at;
        }
    }
    // how the lag moves, second by second
    long long lo = 1 << 30, hi = -(1 << 30);
    std::vector<long long> lags;
    for (long long i = 0; i + 48000 <= n; i += 48000) {
        if (rms(chip, from + i, 48000) < 150) continue;
        double r = 0;
        long long at = lag;
        double best = -2;
        for (long long l = lag - 40; l <= lag + 40; ++l) {
            r = corr(native, chip, from + i, 48000, l, 2, 2);
            if (r > best) best = r, at = l;
        }
        if (best < 0.5) continue;  // no clear place in this second
        lags.push_back(at);
        lo = std::min(lo, at);
        hi = std::max(hi, at);
    }
    int clicks_a = 0, clicks_c = 0;
    for (long long i = 1; i < n; ++i)
        for (int ch = 0; ch < 2; ++ch) {
            if (std::fabs(sample(native, from + lag + i, ch) - sample(native, from + lag + i - 1, ch)) > 12000) ++clicks_a;
            if (std::fabs(sample(chip, from + i, ch) - sample(chip, from + i - 1, ch)) > 12000) ++clicks_c;
        }
    std::printf("%-14s %6.1f-%6.1f s  lag %+5lld (%+.2f ms)", sc.name.c_str(), sc.from, sc.to, lag, static_cast<double>(lag) / 48.0);
    if (!lags.empty()) std::printf(", per second %+lld..%+lld over %zu s", lo, hi, lags.size());
    std::printf("\n    r L %.4f R %.4f   level native %.1f chip %.1f dBFS (%+.2f dB)   residual %.1f dB   envelope r %.4f\n", rl, rr, db(ra), db(rc),
                db(ra) - db(rc), ref > 0 && err > 0 ? 10.0 * std::log10(err / ref) : -120.0, env);
    std::printf("    differ %lld of %lld samples (%.3f %%), largest %.0f at %.3f s\n", differ, n * 2, n ? 100.0 * static_cast<double>(differ) / (2.0 * static_cast<double>(n)) : 0.0, most,
                sc.from + static_cast<double>(most_at) / 48000.0);
    std::printf("    holes %d, extra %d of %d audible 50 ms windows%s%s%s%s   clicks native %d chip %d\n", holes, extras, audible, holes ? "; holes at" : "",
                where_holes.c_str(), extras ? "; extra at" : "", where_extras.c_str(), clicks_a, clicks_c);
}

}

int main(int argc, char **argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: compare native.wav chip.wav [--scene NAME:FROM:TO]... [--search MS] [--table FROM:TO]\n");
        return 2;
    }
    Wav native, chip;
    if (!load(argv[1], native) || !load(argv[2], chip)) {
        std::fprintf(stderr, "cannot read the WAV files\n");
        return 1;
    }
    std::vector<Scene> scenes;
    long long search = 2400;
    double table_from = -1, table_to = -1;
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--scene" && i + 1 < argc) {
            const std::string v = argv[++i];
            const std::size_t p = v.find(':'), q = v.find(':', p + 1);
            if (p == std::string::npos || q == std::string::npos) continue;
            scenes.push_back({v.substr(0, p), std::atof(v.substr(p + 1, q - p - 1).c_str()), std::atof(v.substr(q + 1).c_str())});
        } else if (a == "--search" && i + 1 < argc) search = static_cast<long long>(std::atof(argv[++i]) * 48.0);
        else if (a == "--table" && i + 1 < argc) std::sscanf(argv[++i], "%lf:%lf", &table_from, &table_to);
    }
    std::printf("native %s: %.2f s   chip %s: %.2f s\n", argv[1], static_cast<double>(native.frames) / 48000.0, argv[2], static_cast<double>(chip.frames) / 48000.0);
    if (scenes.empty() && table_from < 0) scenes.push_back({"whole", 0.0, static_cast<double>(std::min(native.frames, chip.frames)) / 48000.0});
    for (const Scene &s : scenes) report(native, chip, s, search);
    if (table_from >= 0) {
        std::printf("second   lag     r      native    chip   diff dB\n");
        for (double t = table_from; t + 1 <= table_to; t += 1) {
            const long long from = static_cast<long long>(t * 48000);
            double r = 0;
            const long long lag = best_lag(native, chip, from, 48000, search, &r);
            const double a = rms(native, from + lag, 48000), c = rms(chip, from, 48000);
            std::printf("%6.0f %+6lld %7.4f %8.1f %8.1f %+7.2f\n", t, lag, r, db(a), db(c), db(a) - db(c));
        }
    }
    return 0;
}
