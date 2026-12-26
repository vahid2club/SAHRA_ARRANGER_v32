// Mixing desk: per-part inserts and sends, reverb and delay returns, master bus
static const StringArray delayTimes { "1/2", "1/4", "1/8D", "1/8", "1/16" };
static const double delayBeats[] = { 2.0, 1.0, 0.75, 0.5, 0.25 };
constexpr int STRIPS = PARTS + 1;   // the parts, then the master
enum Knob { K_LOW, K_MID, K_HIGH, K_DRIVE, K_COMP, K_PAN, K_REV, K_DLY, KNOBS };

struct MixDesk
{
    std::atomic<int> knob[STRIPS][KNOBS];
    std::atomic<int> revSize { 55 }, revDamp { 50 }, revLevel { 80 }, dlyTime { 2 }, dlyFeed { 35 }, dlyLevel { 80 };
    std::atomic<int> ceiling { 0 }, masterVol { 80 }, revPan { 0 }, dlyPan { 0 }, mstPan { 0 };
    std::atomic<float> meter[STRIPS + 2];   // parts, master, reverb, delay

    struct Channel { IIRFilter f[3][2]; int set[3] { 999, 999, 999 }; float env = 0; };
    Channel ch[STRIPS];
    AudioBuffer<float> part[PARTS], revBus, dlyBus, line;
    Reverb reverb;
    double sr = 44100;
    int write = 0;
    float limit = 1.0f;

    MixDesk()
    {
        for (auto& s : knob) for (auto& k : s) k = 0;
        for (auto& m : meter) m = 0.0f;
    }
    void prepare(double rate, int size)
    {
        sr = rate;
        for (auto& b : part) b.setSize(2, jmax(size, 8192));
        revBus.setSize(2, jmax(size, 8192)); dlyBus.setSize(2, jmax(size, 8192));
        line.setSize(2, (int) (rate * 6.0)); line.clear(); write = 0;
        reverb.setSampleRate(rate); reverb.reset();
        for (auto& c : ch) { for (int b = 0; b < 3; ++b) { c.set[b] = 999; c.f[b][0].reset(); c.f[b][1].reset(); } c.env = 0; }
        limit = 1.0f;
    }
    void begin(int n)
    {
        for (auto& b : part) { b.setSize(2, n, false, false, true); b.clear(); }
        revBus.setSize(2, n, false, false, true); revBus.clear();
        dlyBus.setSize(2, n, false, false, true); dlyBus.clear();
    }
    void inserts(int s, AudioBuffer<float>& b)   // EQ, drive, compressor
    {
        auto& c = ch[s];
        const int n = b.getNumSamples(), channels = jmin(2, b.getNumChannels());
        for (int band = 0; band < 3; ++band)
        {
            const int db = knob[s][K_LOW + band].load();
            if (db != c.set[band])
            {
                const float gain = Decibels::decibelsToGain((float) db);
                const auto co = band == 0 ? IIRCoefficients::makeLowShelf(sr, 150.0, 0.707, gain)
                              : band == 1 ? IIRCoefficients::makePeakFilter(sr, 1000.0, 0.8, gain)
                                          : IIRCoefficients::makeHighShelf(sr, 5000.0, 0.707, gain);
                for (auto& f : c.f[band]) f.setCoefficients(co);
                c.set[band] = db;
            }
            if (db != 0) for (int x = 0; x < channels; ++x) c.f[band][x].processSamples(b.getWritePointer(x), n);
        }
        if (const int d = knob[s][K_DRIVE].load(); d > 0)
        {
            const float g = 1.0f + d * 0.08f, norm = 1.0f / std::tanh(g * 0.7f) * 0.7f;
            for (int x = 0; x < channels; ++x) { auto* p = b.getWritePointer(x); for (int i = 0; i < n; ++i) p[i] = std::tanh(p[i] * g) * norm; }
        }
        if (const int a = knob[s][K_COMP].load(); a > 0)
        {
            const float threshold = -36.0f * a / 100.0f, ratio = 1.0f + 3.0f * a / 100.0f, slope = 1.0f - 1.0f / ratio;
            const float makeup = -threshold * slope * 0.5f;
            const float up = (float) std::exp(-1.0 / (0.008 * sr)), down = (float) std::exp(-1.0 / (0.12 * sr));
            for (int i = 0; i < n; ++i)
            {
                float level = 0;
                for (int x = 0; x < channels; ++x) level = jmax(level, std::abs(b.getSample(x, i)));
                c.env = level + (level > c.env ? up : down) * (c.env - level);
                const float over = Decibels::gainToDecibels(c.env) - threshold;
                const float g = Decibels::decibelsToGain(makeup - (over > 0 ? over * slope : 0.0f));
                for (int x = 0; x < channels; ++x) b.getWritePointer(x)[i] *= g;
            }
        }
    }
    static void balance(AudioBuffer<float>& b, int value)
    {
        const float pan = value / 100.0f;
        b.applyGain(0, 0, b.getNumSamples(), jmin(1.0f, 1.0f - pan));
        if (b.getNumChannels() > 1) b.applyGain(1, 0, b.getNumSamples(), jmin(1.0f, 1.0f + pan));
    }
    void note(int i, float level) { meter[i] = jmax(level, meter[i].load() * 0.85f); }
    void process(AudioBuffer<float>& out, double bpm, const std::atomic<int>* volume)
    {
        const int n = out.getNumSamples();
        out.clear();
        const int outs = jmin(2, out.getNumChannels());
        for (int s = 0; s < PARTS; ++s)
        {
            auto& b = part[s];
            inserts(s, b);
            const float gain = volume[s].load() / 80.0f, pan = knob[s][K_PAN].load() / 100.0f;
            b.applyGain(0, 0, n, gain * jmin(1.0f, 1.0f - pan)); b.applyGain(1, 0, n, gain * jmin(1.0f, 1.0f + pan));
            note(s, b.getMagnitude(0, n));
            for (int x = 0; x < 2; ++x)
            {
                if (x < outs) out.addFrom(x, 0, b, x, 0, n);
                revBus.addFrom(x, 0, b, x, 0, n, knob[s][K_REV].load() / 100.0f);
                dlyBus.addFrom(x, 0, b, x, 0, n, knob[s][K_DLY].load() / 100.0f);
            }
        }
        Reverb::Parameters rp;
        rp.roomSize = revSize.load() / 100.0f; rp.damping = revDamp.load() / 100.0f; rp.wetLevel = 0.5f; rp.dryLevel = 0; rp.width = 1.0f;
        reverb.setParameters(rp);
        reverb.processStereo(revBus.getWritePointer(0), revBus.getWritePointer(1), n);
        revBus.applyGain(revLevel.load() / 80.0f); balance(revBus, revPan.load());
        note(PARTS + 1, revBus.getMagnitude(0, n));
        const int size = line.getNumSamples(), delay = jlimit(1, size - 1, (int) (delayBeats[jlimit(0, 4, dlyTime.load())] * 60.0 / jmax(20.0, bpm) * sr));
        const float feed = dlyFeed.load() / 100.0f;
        for (int i = 0; i < n; ++i)
        {
            for (int x = 0; x < 2; ++x)
            {
                const float echo = line.getSample(x, (write - delay + size) % size);
                line.setSample(x, write, dlyBus.getSample(x, i) + echo * feed);
                dlyBus.setSample(x, i, echo * dlyLevel.load() / 80.0f);
            }
            write = (write + 1) % size;
        }
        balance(dlyBus, dlyPan.load());
        note(PARTS + 2, dlyBus.getMagnitude(0, n));
        for (int x = 0; x < outs; ++x) { out.addFrom(x, 0, revBus, x, 0, n); out.addFrom(x, 0, dlyBus, x, 0, n); }
        inserts(PARTS, out);
        out.applyGain(masterVol.load() / 80.0f); balance(out, mstPan.load());
        const float top = Decibels::decibelsToGain(ceiling.load() - 0.3f), release = (float) std::exp(-1.0 / (0.08 * sr));
        for (int i = 0; i < n; ++i)   // limiter: never above the ceiling
        {
            float level = 0;
            for (int x = 0; x < outs; ++x) level = jmax(level, std::abs(out.getSample(x, i)));
            const float need = level > top ? top / level : 1.0f;
            limit = need < limit ? need : need + release * (limit - need);
            for (int x = 0; x < outs; ++x) out.getWritePointer(x)[i] *= limit;
        }
        note(PARTS, out.getMagnitude(0, n));
    }
    String save() const
    {
        StringArray v;
        for (auto& s : knob) for (auto& k : s) v.add(String(k.load()));
        for (auto* k : { &revSize, &revDamp, &revLevel, &dlyTime, &dlyFeed, &dlyLevel, &ceiling, &masterVol, &revPan, &dlyPan, &mstPan }) v.add(String(k->load()));
        return v.joinIntoString(" ");
    }
    void restore(const String& text)   // empty (old preset) = flat desk
    {
        const auto v = StringArray::fromTokens(text, false);
        const int def[] = { 55, 50, 80, 2, 35, 80, 0, 80, 0, 0, 0 };
        std::atomic<int>* rest[] = { &revSize, &revDamp, &revLevel, &dlyTime, &dlyFeed, &dlyLevel, &ceiling, &masterVol, &revPan, &dlyPan, &mstPan };
        int i = 0;
        for (auto& s : knob) for (auto& k : s) { k = i < v.size() ? v[i].getIntValue() : 0; ++i; }
        for (int r = 0; r < 11; ++r, ++i) rest[r]->store(i < v.size() ? v[i].getIntValue() : def[r]);
    }
};
