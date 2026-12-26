// Parts, built-in synth and tempo-synced audio loop
enum Part { P_ARP, P_GTR, P_DRUM, P_CHORD, P_BASS, P_LOOP, PARTS };
static const int partChannel[PARTS] = { 1, 2, 10, 3, 4, 16 };
static const char* partName[PARTS] = { "ARP", "GUITAR", "DRUM", "CHORD", "BASS", "LOOP" };

struct Synth
{
    enum Kind { Pluck, String_, Pad, Bass, Drum };
    struct V { bool active = false, released = false; int part = 0, note = 0, kind = 0, pos = 0, len = 2;
               float vel = 0, env = 0, lp = 0; double t = 0, ph = 0, ph2 = 0, freq = 440; std::vector<float> ks; };
    V v[64];
    double sr = 44100;
    Random rnd;
    void prepare(double rate) { sr = rate; for (auto& x : v) { x.ks.assign((size_t) (rate / 20.0) + 4, 0.0f); x.active = false; } }
    void reset() { for (auto& x : v) x.active = false; }
    void on(int part, int note, int velocity, bool strummed)
    {
        V* x = &v[0];
        for (auto& c : v) { if (!c.active) { x = &c; break; } if (c.t > x->t) x = &c; }
        if (x->ks.empty()) return;
        x->active = true; x->released = false; x->part = part; x->note = note; x->vel = velocity / 127.0f;
        x->t = x->ph = x->ph2 = 0; x->env = 0; x->lp = 0; x->freq = 440.0 * std::pow(2.0, (note - 69) / 12.0);
        x->kind = part == P_DRUM ? Drum : part == P_BASS ? Bass : part == P_GTR || strummed ? String_ : part == P_CHORD ? Pad : Pluck;
        if (x->kind == String_)   // Karplus-Strong: a burst of noise in a delay line
        {
            x->len = jlimit(2, (int) x->ks.size() - 1, roundToInt(sr / x->freq)); x->pos = 0;
            float last = 0;
            for (int i = 0; i < x->len; ++i) { last = 0.5f * (last + rnd.nextFloat() * 2 - 1); x->ks[(size_t) i] = last; }
        }
    }
    void off(int part, int note) { for (auto& x : v) if (x.active && x.part == part && x.note == note) x.released = true; }
    void releaseAll() { for (auto& x : v) x.released = true; }
    float next(V& x)
    {
        const double dt = 1.0 / sr, tau = MathConstants<double>::twoPi;
        x.t += dt;
        x.ph = std::fmod(x.ph + x.freq * dt, 1.0); x.ph2 = std::fmod(x.ph2 + x.freq * 1.006 * dt, 1.0);
        float s = 0;
        if (x.kind == Drum)
        {
            const float noise = rnd.nextFloat() * 2 - 1;
            const int n = x.note;
            double decay = 0.08;
            x.lp += 0.45f * (noise - x.lp);
            const float high = noise - x.lp;
            if (n == 35 || n == 36) { decay = 0.16; s = (float) std::sin(tau * (48 * x.t + 3.2 * (1 - std::exp(-x.t * 32)))) * 1.6f; }
            else if (n >= 38 && n <= 40) { decay = 0.11; s = noise * 0.7f + (float) std::sin(tau * 185 * x.t) * 0.6f; }
            else if (n == 42 || n == 44) { decay = 0.035; s = high; }
            else if (n == 46) { decay = 0.22; s = high; }
            else if (n == 49 || n == 51 || n == 52 || n == 55 || n == 57 || n == 59) { decay = 0.6; s = high * 0.8f; }
            else if (n >= 41 && n <= 50) { decay = 0.18; s = (float) std::sin(tau * (70 + (n - 41) * 14) * x.t); }
            else s = (float) std::sin(tau * x.freq * x.t);
            const float e = (float) std::exp(-x.t / decay);
            if (e < 0.002f) x.active = false;
            return s * e * x.vel;
        }
        const float attack = x.kind == Pad ? 0.12f : 0.003f, release = x.kind == Pad ? 0.3f : x.kind == String_ ? 0.09f : 0.05f;
        if (x.released) x.env -= (float) (dt / release) * jmax(x.env, 0.05f) * 3.0f;
        else x.env = jmin(1.0f, x.env + (float) dt / attack);
        if (x.released && x.env <= 0.001f) { x.active = false; return 0; }
        if (x.kind == String_)
        {
            const int nx = (x.pos + 1) % x.len;
            s = x.ks[(size_t) x.pos];
            x.ks[(size_t) x.pos] = 0.498f * (s + x.ks[(size_t) nx]);
            x.pos = nx; s *= 1.4f;
            if (x.t > 8) x.active = false;
        }
        else if (x.kind == Pad)
        {
            x.lp += 0.12f * ((float) (x.ph + x.ph2 - 1.0) - x.lp);
            s = x.lp * 0.8f;
        }
        else if (x.kind == Bass)
        {
            x.lp += 0.07f * ((float) (2 * x.ph - 1) - x.lp);
            s = (float) std::sin(tau * x.ph) * 0.9f + x.lp * 0.5f;
        }
        else s = (float) (4 * std::abs(x.ph - 0.5) - 1) * (float) std::exp(-x.t * 2.5);
        return s * x.env * x.vel;
    }
    void render(float* out)   // one mono sum per part; the mixer does the rest
    {
        for (int p = 0; p < PARTS; ++p) out[p] = 0;
        for (auto& x : v) if (x.active) out[x.part] += next(x) * 0.224f;
    }
};

struct LoopTrack
{
    AudioBuffer<float> source, ready;   // ready = stretched to the project tempo
    double sourceRate = 44100, builtBpm = 0, builtRate = 0;
    int builtBeats = 0;
    std::atomic<int> beats { 8 };
    std::atomic<bool> changed { false };
    String path;
    SpinLock* guard = nullptr;   // guards "ready"; one lock shared by all loops of the plugin

    bool load(const File& f)
    {
        AudioFormatManager fm; fm.registerBasicFormats();
        std::unique_ptr<AudioFormatReader> r(fm.createReaderFor(f));
        if (r == nullptr || r->lengthInSamples < 2048 || r->lengthInSamples > r->sampleRate * 120) return false;
        AudioBuffer<float> b(2, (int) r->lengthInSamples);
        r->read(&b, 0, b.getNumSamples(), 0, true, true);
        source = std::move(b); sourceRate = r->sampleRate; path = f.getFullPathName();
        const double seconds = source.getNumSamples() / sourceRate;
        const auto name = f.getFileNameWithoutExtension().toLowerCase();
        double hint = 0;   // "xxx_120bpm" in the file name
        if (name.contains("bpm")) hint = name.upToFirstOccurrenceOf("bpm", false, false).trimCharactersAtEnd(" _-")
                                             .retainCharacters("0123456789 _-.").fromLastOccurrenceOf("_", false, false)
                                             .fromLastOccurrenceOf("-", false, false).fromLastOccurrenceOf(" ", false, false).getDoubleValue();
        int n = 4;
        if (hint > 30 && hint < 300) n = jmax(1, roundToInt(seconds * hint / 60.0));
        else
        {
            while (n * 60.0 / seconds < 70 && n < 256) n *= 2;
            while (n * 60.0 / seconds >= 180 && n > 1) n /= 2;
        }
        beats = n; changed = true;
        return true;
    }
    void clear()
    {
        const SpinLock::ScopedLockType l(*guard);
        source.setSize(0, 0); ready.setSize(0, 0); path.clear();
    }
    // time-stretch without changing pitch (WSOLA), circular so the loop point is seamless
    static AudioBuffer<float> stretch(const AudioBuffer<float>& in, int outLen)
    {
        const int inLen = in.getNumSamples(), N = 2048, hop = N / 2, seek = 512;
        AudioBuffer<float> out(2, outLen);
        if (std::abs(outLen - inLen) < inLen / 500)   // same tempo: keep the original audio
        {
            for (int c = 0; c < 2; ++c) for (int i = 0; i < outLen; ++i) out.setSample(c, i, in.getSample(c, i % inLen));
            return out;
        }
        out.clear();
        std::vector<float> weight((size_t) outLen, 0.0f), mono((size_t) inLen), win((size_t) N);
        for (int i = 0; i < inLen; ++i) mono[(size_t) i] = in.getSample(0, i) + in.getSample(1, i);
        for (int i = 0; i < N; ++i) win[(size_t) i] = 0.5f - 0.5f * std::cos(MathConstants<float>::twoPi * i / N);
        auto wrap = [](long long i, int n) { return (int) (((i % n) + n) % n); };
        const double ratio = (double) inLen / outLen;
        long long prev = 0;
        for (int start = 0; start < outLen; start += hop)
        {
            long long pos = (long long) std::llround(start * ratio);
            if (start > 0)
            {
                const long long want = prev + hop;   // what would naturally follow the last frame
                double best = -1e30; long long chosen = pos;
                for (int d = -seek; d <= seek; d += 4)
                {
                    double sum = 0;
                    for (int i = 0; i < hop; i += 4) sum += mono[(size_t) wrap(pos + d + i, inLen)] * mono[(size_t) wrap(want + i, inLen)];
                    if (sum > best) { best = sum; chosen = pos + d; }
                }
                pos = chosen;
            }
            prev = pos;
            for (int i = 0; i < N; ++i)
            {
                const int to = wrap(start + i, outLen), from = wrap(pos + i, inLen);
                for (int c = 0; c < 2; ++c) out.addSample(c, to, in.getSample(c, from) * win[(size_t) i]);
                weight[(size_t) to] += win[(size_t) i];
            }
        }
        for (int c = 0; c < 2; ++c) for (int i = 0; i < outLen; ++i)
            out.setSample(c, i, out.getSample(c, i) / jmax(0.001f, weight[(size_t) i]));
        return out;
    }
    void update(double bpm, double rate)   // message thread
    {
        if (source.getNumSamples() == 0 || bpm <= 0) return;
        const int n = beats.load();
        if (!changed.exchange(false) && std::abs(bpm - builtBpm) < 0.05 && rate == builtRate && n == builtBeats) return;
        builtBpm = bpm; builtRate = rate; builtBeats = n;
        const int len = jmax(1, (int) (source.getNumSamples() * rate / sourceRate));
        AudioBuffer<float> at(2, len);   // source at the project sample rate
        for (int c = 0; c < 2; ++c) for (int i = 0; i < len; ++i)
        {
            const double x = i * sourceRate / rate; const int k = (int) x; const float f = (float) (x - k);
            const int last = source.getNumSamples() - 1;
            at.setSample(c, i, source.getSample(c, jmin(k, last)) * (1 - f) + source.getSample(c, jmin(k + 1, last)) * f);
        }
        auto out = stretch(at, jlimit(2048, (int) (rate * 240), (int) std::llround(n * 60.0 / bpm * rate)));
        const SpinLock::ScopedLockType l(*guard);
        std::swap(ready, out);
    }
};
