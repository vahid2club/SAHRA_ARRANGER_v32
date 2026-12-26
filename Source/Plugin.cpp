#include <juce_audio_utils/juce_audio_utils.h>
#include "BinaryData.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <vector>
using namespace juce;

static const StringArray speeds { "1/1D","1/1","1/2D","1/1T","1/2","1/4D","1/2T","1/4","1/8D","1/4T","1/8","1/16D","1/8T","1/16","1/32D","1/16T","1/32","1/32T","1/64" };
static const double speedLen[] = { 6, 4, 3, 8.0/3, 2, 1.5, 4.0/3, 1, .75, 2.0/3, .5, .375, 1.0/3, .25, .1875, 1.0/6, .125, 1.0/12, .0625 };
static const StringArray filters { "Off","First","Last","Lowest","Highest","Fixed C3" };
static const StringArray meters { "2/4","3/4","4/4","5/8","6/8","7/8" };
static const int meterNum[] = { 2,3,4,5,6,7 }, meterDen[] = { 4,4,4,8,8,8 };
static const StringArray modes { "Up","Down","Up/Down","Random","Order","Chord" };
static const StringArray starts { "Next Beat","Next 1/4","Next 1/2","Next Bar" }, sections { "ARP","GUITAR","DRUM","CHORD","BASS","LOOP" };
static const StringArray roots { "C","C#","D","D#","E","F","F#","G","G#","A","A#","B" }, quals { "","m","7","maj7","m7","sus4" };
// chord id = root * 6 + quality, found from a set of pitch classes
static int detectChord(int pcs, int bass)
{
    static const int sets[] = { 0x91, 0x89, 0x491, 0x891, 0x489, 0xA1 };
    for (int i = 0; i < 12; ++i)
    {
        const int root = (bass + i) % 12, rel = ((pcs >> root) | (pcs << (12 - root))) & 0xFFF;
        for (int q = 0; q < 6; ++q) if (rel == sets[q]) return root * 6 + q;
    }
    return bass * 6 + ((pcs >> ((bass + 3) % 12)) & 1);
}
// real fingerings (strings 6..1); position 1-3 = from the lowest fret upwards
static void voiceChord(int id, int position, int* out)
{
    static const int E[6][6] = {{0,2,2,1,0,0},{0,2,2,0,0,0},{0,2,0,1,0,0},{0,2,1,1,0,0},{0,2,0,0,0,0},{0,2,2,2,0,0}};
    static const int A[6][6] = {{-1,0,2,2,2,0},{-1,0,2,2,1,0},{-1,0,2,0,2,0},{-1,0,2,1,2,0},{-1,0,2,0,1,0},{-1,0,2,2,3,0}};
    static const int D[6][6] = {{-1,-1,0,2,3,2},{-1,-1,0,2,3,1},{-1,-1,0,2,1,2},{-1,-1,0,2,2,2},{-1,-1,0,2,1,1},{-1,-1,0,2,3,3}};
    static const int openC[] = {-1,3,2,0,1,0}, openG[] = {3,2,0,0,0,3}, tune[] = {40,45,50,55,59,64};
    const int root = id / 6, q = id % 6;
    struct Shape { int fret; const int* f; };
    std::vector<Shape> v { {(root + 8) % 12, E[q]}, {(root + 3) % 12, A[q]}, {(root + 10) % 12, D[q]} };
    std::sort(v.begin(), v.end(), [](const Shape& a, const Shape& b) { return a.fret < b.fret; });
    if (q == 0 && root == 0) v.insert(v.begin(), {0, openC});
    if (q == 0 && root == 7) v.insert(v.begin(), {0, openG});
    const auto sh = v[(size_t) jlimit(0, 2, position - 1)];
    for (int k = 0; k < 6; ++k) out[k] = sh.f[k] < 0 ? -1 : tune[k] + sh.f[k] + sh.fret;
}
// smooth voicing: pick the bass (root / 3rd / 5th) nearest to the anchor C, so chords stay in one register
static int bassTone(int id, int sel, int anchor, int& pitch)
{
    static const int iv[6][3] = {{0,4,7},{0,3,7},{0,4,7},{0,4,7},{0,3,7},{0,5,7}}, weight[3] = { -2, 2, 0 };
    int best = 0, cost = 1000;
    for (int k = 0; k < 3; ++k)
    {
        const int p = anchor + (id / 6 + iv[id % 6][k] + 5) % 12 - 5, c = std::abs(p - anchor) + weight[k];
        if (sel == k + 1 || (sel == 0 && c < cost)) { best = k; cost = c; pitch = p; }
    }
    return best;
}
static void voiceGuitar(int id, int sel, int position, int anchor, int* out)
{
    static const int sets[] = { 0x91, 0x89, 0x491, 0x891, 0x489, 0xA1 };
    int bass = anchor;
    if (bassTone(id, sel, anchor, bass) == 0)   // root position: real guitar fingering
    {
        voiceChord(id, position, out);
        int lowest = 127;
        for (int k = 0; k < 6; ++k) if (out[k] >= 0) lowest = jmin(lowest, out[k]);
        for (int k = 0; k < 6; ++k) if (out[k] >= 0) out[k] = jlimit(0, 127, out[k] + bass - lowest);
        return;
    }
    out[0] = bass;
    for (int k = 1; k < 6; ++k)   // inversion: stack chord tones above the bass
    {
        int n = out[k - 1] + 3;
        while (!(sets[id % 6] & (1 << ((n - id / 6 + 120) % 12)))) ++n;
        out[k] = n;
    }
}
constexpr int BARS = 16, KEY1 = 36;   // KEY1 = C1 in Cubase: keys C1..D#2 play chord slots 1..16
constexpr int ROWS = 24, STEPS = 64, DRUMS = 64;   // DRUMS = maximum drum rows

// drum lanes: Velocity, Repeats, Probability, Offset (late, % of step), Gate
static const int laneLo[] = { 1, 1, 0, 0, 5 }, laneHi[] = { 127, 4, 100, 50, 100 }, laneDef[] = { 100, 1, 100, 0, 100 };

#include "Band.h"
#include "Mix.h"
#include "Samples.h"

struct InstWindow : DocumentWindow
{
    InstWindow(const String& name, AudioProcessorEditor* ed)
        : DocumentWindow(name, Colours::black, DocumentWindow::closeButton)
    {
        setUsingNativeTitleBar(true); setContentOwned(ed, true); setResizable(ed->isResizable(), false);
        setAlwaysOnTop(true); centreWithSize(getWidth(), getHeight()); setVisible(true);
    }
    void closeButtonPressed() override { setVisible(false); }
};

class Arp : public AudioProcessor, private Timer
{
public:
    // mixer: one strip per part
    std::atomic<bool> pMute[PARTS], pSolo[PARTS], pSynth[PARTS];
    std::atomic<int> pVol[PARTS], chordMode { 0 }, bass[STEPS], btie[STEPS];
    std::atomic<bool> bassFollow { true };
    std::atomic<int> shownChord { 0 };
    std::atomic<double> bpmNow { 120.0 };
    LoopTrack loops[10];   // one per scene
    SpinLock loopGuard;
    int playingLoop = -1;      // audio thread
    double loopAnchor = 0;
    LoopTrack& curLoop() { return loops[scene.load()]; }
    Synth synth;
    MixDesk desk;
    SampleBank samples;
    int sampleScene = -1;
    static int sampleSlot(int sc) { return sc == 0 ? 0 : sc >= 5 ? sc - 4 : -1; }   // scene -> sample slot
    void followScene(bool active)   // start a scene's sample when it becomes the one playing
    {
        const int now = active ? scene.load() : -1;
        if (now == sampleScene) return;
        if (const int old = sampleSlot(sampleScene); old >= 0 && samples.slot[old].mode == SampleBank::LOOP) samples.slot[old].command = 2;
        if (const int fresh = sampleSlot(now); fresh >= 0) samples.slot[fresh].command = 1;
        sampleScene = now;
    }
    void stopSamples() { for (auto& x : samples.slot) x.command = 2; }
    float loopGain = 0;
    ~Arp() override { stopTimer(); }
    void timerCallback() override
    {
        if (const int n = pendingLen.load(); n > 0)
        {
            auto* p = params.getParameter("length");
            p->setValueNotifyingHost(p->convertTo0to1((float) n));
            pendingLen = 0;
        }
        for (auto& l : loops) l.update(bpmNow.load(), sampleRate);
        if (mapDirty.exchange(false)) saveMap();
    }
    bool audible(int part) const
    {
        bool solo = false;
        for (auto& x : pSolo) solo = solo || x.load();
        return !pMute[part].load() && (!solo || pSolo[part].load());
    }
    AudioProcessorValueTreeState params;
    std::atomic<uint64> aon[STEPS], atie[STEPS], amute[STEPS];   // bit r = offset r - 24
    std::atomic<int> mask[STEPS], vel[STEPS], tie[STEPS], gtr[STEPS], barChord[BARS], pan[STEPS], slide[STEPS];
    std::atomic<int> playSlot { -1 };
    std::atomic<int> playStep { -1 };
    std::atomic<uint64> drum[STEPS], dmute { 0 }, dsolo { 0 };
    std::atomic<int> dvel[DRUMS][STEPS], extra[4][DRUMS][STEPS];
    std::atomic<int> drumNote[DRUMS], drumRows { 1 };   // MIDI note per row, number of rows in use
    static uint64 bit(int r) { return (uint64) 1 << r; }
    int addDrumRow(int note)
    {
        const int n = drumRows.load();
        if (n >= DRUMS) return -1;
        drumNote[n] = note; drumRows = n + 1; return n;
    }
    static uint64 dropBit(uint64 v, int r) { const uint64 low = v & (bit(r) - 1); return low | (((v >> r) >> 1) << r); }
    void removeDrumRow(int r)
    {
        const int n = drumRows.load();
        if (n <= 1 || r < 0 || r >= n) return;
        for (int i = 0; i < STEPS; ++i) drum[i] = dropBit(drum[i].load(), r);
        const ScopedLock lock(patLock);
        for (auto& p : patterns)
        {
            for (auto& h : p.hits) h = dropBit(h, r);
            for (int l = 0; l < 5; ++l)
            {
                for (int k = r; k < n - 1; ++k) for (int i = 0; i < STEPS; ++i) p.lanes[l][k][i] = p.lanes[l][k + 1][i];
                for (auto& v : p.lanes[l][n - 1]) v = laneDef[l];
            }
        }
        for (auto& c : scenes)
            for (auto& p : c.patterns)
            {
                for (auto& h : p.hits) h = dropBit(h, r);
                for (int l = 0; l < 5; ++l)
                {
                    for (int k = r; k < n - 1; ++k) for (int i = 0; i < STEPS; ++i) p.lanes[l][k][i] = p.lanes[l][k + 1][i];
                    for (auto& v : p.lanes[l][n - 1]) v = laneDef[l];
                }
            }
        dmute = dropBit(dmute.load(), r); dsolo = dropBit(dsolo.load(), r);
        for (int k = r; k < n - 1; ++k)
        {
            drumNote[k] = drumNote[k + 1].load();
            for (int l = 0; l < 5; ++l) for (int i = 0; i < STEPS; ++i) lane(l, k, i) = lane(l, k + 1, i).load();
        }
        for (int l = 0; l < 5; ++l) for (int i = 0; i < STEPS; ++i) lane(l, n - 1, i) = laneDef[l];
        drumRows = n - 1;
    }
    std::atomic<int>& lane(int n, int r, int s) { return n == 0 ? dvel[r][s] : extra[n - 1][r][s]; }
    void resetLanes() { for (int n = 0; n < 5; ++n) for (int r = 0; r < DRUMS; ++r) for (int i = 0; i < STEPS; ++i) lane(n, r, i) = laneDef[n]; }

    static constexpr int MAXPAT = 16;
    struct Pattern
    {
        uint64 hits[STEPS] {};
        int lanes[5][DRUMS][STEPS];
        Pattern() { for (int l = 0; l < 5; ++l) for (auto& r : lanes[l]) for (auto& v : r) v = laneDef[l]; }
    };
    std::vector<Pattern> patterns = std::vector<Pattern>(1);   // the current one lives in the atomics
    std::atomic<int> curPattern { 0 };
    CriticalSection patLock;
    void capture(Pattern& p)
    {
        for (int i = 0; i < STEPS; ++i) p.hits[i] = drum[i].load();
        for (int l = 0; l < 5; ++l) for (int r = 0; r < DRUMS; ++r) for (int i = 0; i < STEPS; ++i) p.lanes[l][r][i] = lane(l, r, i).load();
    }
    void apply(const Pattern& p)
    {
        for (int l = 0; l < 5; ++l) for (int r = 0; r < DRUMS; ++r) for (int i = 0; i < STEPS; ++i) lane(l, r, i) = p.lanes[l][r][i];
        for (int i = 0; i < STEPS; ++i) drum[i] = p.hits[i];
    }
    // ---- arranger scenes: intro, 4 variations, 4 fills, ending. The live one sits in the atomics.
    static constexpr int SCENES = 10, S_INTRO = 0, S_VAR1 = 1, S_FILL1 = 5, S_END = 9;
    struct Scene
    {
        std::vector<Pattern> patterns = std::vector<Pattern>(1);
        int curPattern = 0, chordMode = 4, length = 16;
        uint64 aon[STEPS] {}, atie[STEPS] {}, amute[STEPS] {};
        int mask[STEPS] {}, vel[STEPS], tie[STEPS] {}, gtr[STEPS] {}, pan[STEPS], slide[STEPS] {}, bass[STEPS] {}, btie[STEPS] {};
        Scene() { for (auto& v : vel) v = 100; for (auto& v : pan) v = 64; patterns.reserve(MAXPAT); }
        bool used() const
        {
            for (int i = 0; i < STEPS; ++i)
            {
                if (aon[i] || gtr[i] || bass[i]) return true;
                for (auto& p : patterns) if (p.hits[i]) return true;
            }
            return false;
        }
    };
    Scene scenes[SCENES];
    std::atomic<int> scene { S_VAR1 }, queued { -1 }, lastVar { S_VAR1 }, pendingLen { 0 };
    std::atomic<bool> shift { false }, run { false }, sceneUsed[SCENES] {};
    int seqLength() const { const int n = pendingLen.load(); return n > 0 ? n : get("length"); }
    void copyLive(Scene& d)   // everything except the drum patterns
    {
        for (int i = 0; i < STEPS; ++i)
        {
            d.aon[i] = aon[i]; d.atie[i] = atie[i]; d.amute[i] = amute[i]; d.mask[i] = mask[i]; d.vel[i] = vel[i]; d.tie[i] = tie[i];
            d.gtr[i] = gtr[i]; d.pan[i] = pan[i]; d.slide[i] = slide[i]; d.bass[i] = bass[i]; d.btie[i] = btie[i];
        }
        d.chordMode = chordMode; d.length = seqLength();
    }
    // no memory allocation here: it also runs on the audio thread
    bool switchScene(int n)
    {
        const ScopedTryLock lock(patLock);
        if (!lock.isLocked()) return false;
        const int old = scene.load();
        if (n < 0 || n >= SCENES || n == old) return true;
        auto& from = scenes[old];
        auto& to = scenes[n];
        copyLive(from);
        capture(patterns[(size_t) curPattern.load()]);
        from.curPattern = curPattern; patterns.swap(from.patterns);
        patterns.swap(to.patterns); curPattern = to.curPattern;
        apply(patterns[(size_t) curPattern.load()]);
        for (int i = 0; i < STEPS; ++i)
        {
            aon[i] = to.aon[i]; atie[i] = to.atie[i]; amute[i] = to.amute[i]; mask[i] = to.mask[i]; vel[i] = to.vel[i]; tie[i] = to.tie[i];
            gtr[i] = to.gtr[i]; pan[i] = to.pan[i]; slide[i] = to.slide[i]; bass[i] = to.bass[i]; btie[i] = to.btie[i];
        }
        chordMode = to.chordMode; pendingLen = to.length;
        scene = n;
        if (n >= S_VAR1 && n < S_FILL1) lastVar = n;
        return true;
    }
    // ---- mapping: targets 0..9 are the scenes, then SHIFT, START, STOP
    static constexpr int T_SHIFT = SCENES, T_START = SCENES + 1, T_STOP = SCENES + 2, T_PAD = SCENES + 3, TARGETS = SCENES + 7;
    std::atomic<int> midiMap[TARGETS], keyMap[TARGETS], learn { -1 };   // midi: note 0..127, CC + 128, -1 = none
    std::atomic<bool> mapDirty { false };
    bool ccDown[128] {};
    static File mapFile() { return dataDir().getChildFile("controls.txt"); }
    void loadMap()
    {
        const auto v = StringArray::fromTokens(mapFile().loadFileAsString(), false);
        for (int t = 0; t < TARGETS; ++t)
        {
            midiMap[t] = 2 * t + 1 < v.size() ? v[2 * t].getIntValue() : -1;
            keyMap[t] = 2 * t + 1 < v.size() ? v[2 * t + 1].getIntValue() : 0;
        }
    }
    void saveMap()
    {
        StringArray v;
        for (int t = 0; t < TARGETS; ++t) { v.add(String(midiMap[t].load())); v.add(String(keyMap[t].load())); }
        mapFile().replaceWithText(v.joinIntoString(" "));
    }
    void assign(std::atomic<int>* map, int target, int code, int none)   // one control drives one button
    {
        for (int t = 0; t < TARGETS; ++t) if (map[t].load() == code) map[t] = none;
        map[target] = code; learn = -1; mapDirty = true;
    }
    void perform(int target)
    {
        if (target >= T_PAD)
        {
            auto& x = samples.slot[SampleBank::FIRST_PAD + target - T_PAD];
            x.command = x.playing.load() && x.mode == SampleBank::LOOP ? 2 : 1;
        }
        else if (target == T_SHIFT) shift = !shift.load();
        else if (target == T_START) run = true;
        else if (target == T_STOP) { run = false; queued = -1; stopSamples(); }
        else if (shift.load() && switchScene(target)) queued = -1;
        else queued = target;
    }
    bool control(const MidiMessage& m)   // true = the message was used by a button
    {
        int code = -1; bool pressed = false;
        if (m.isNoteOnOrOff()) { code = m.getNoteNumber(); pressed = m.isNoteOn(); }
        else if (m.isController() && m.getControllerNumber() < 120)
        {
            const int cc = m.getControllerNumber();
            const bool high = m.getControllerValue() >= 64;
            code = 128 + cc; pressed = high && !ccDown[cc]; ccDown[cc] = high;
        }
        if (code < 0) return false;
        if (const int t = learn.load(); t >= 0 && pressed) { assign(midiMap, t, code, -1); return true; }
        for (int t = 0; t < TARGETS; ++t)
            if (midiMap[t].load() == code) { if (pressed) perform(t); return true; }
        return false;
    }
    void press(int n)   // a scene button
    {
        if (shift.load()) { queued = -1; switchScene(n); }
        else queued = n;
    }
    void refreshUsed()
    {
        const ScopedLock lock(patLock);
        for (int k = 0; k < SCENES; ++k)
        {
            if (k != scene.load()) { sceneUsed[k] = scenes[k].used(); continue; }
            bool any = false;
            for (int i = 0; i < STEPS; ++i) any = any || aon[i].load() || gtr[i].load() || bass[i].load() || drum[i].load();
            sceneUsed[k] = any;
        }
    }
    String encodeScene(const Scene& c) const
    {
        MemoryOutputStream o;
        o.writeInt(c.curPattern); o.writeInt(c.chordMode); o.writeInt(c.length);
        for (int i = 0; i < STEPS; ++i)
        {
            o.writeInt64((int64) c.aon[i]); o.writeInt64((int64) c.atie[i]); o.writeInt64((int64) c.amute[i]);
            for (int v : { c.mask[i], c.vel[i], c.tie[i], c.gtr[i], c.pan[i], c.slide[i], c.bass[i], c.btie[i] }) o.writeInt(v);
        }
        o.writeInt((int) c.patterns.size());
        for (auto& p : c.patterns) o.writeString(encode(p, drumRows.load()));
        return o.getMemoryBlock().toBase64Encoding();
    }
    void decodeScene(const String& text, Scene& c)
    {
        MemoryBlock m;
        c = Scene();
        if (text.isEmpty() || !m.fromBase64Encoding(text)) return;
        MemoryInputStream in(m, false);
        c.curPattern = in.readInt(); c.chordMode = in.readInt(); c.length = jlimit(1, STEPS, in.readInt());
        for (int i = 0; i < STEPS; ++i)
        {
            c.aon[i] = (uint64) in.readInt64(); c.atie[i] = (uint64) in.readInt64(); c.amute[i] = (uint64) in.readInt64();
            for (int* v : { &c.mask[i], &c.vel[i], &c.tie[i], &c.gtr[i], &c.pan[i], &c.slide[i], &c.bass[i], &c.btie[i] }) *v = in.readInt();
        }
        const int count = jlimit(1, MAXPAT, in.readInt());
        c.patterns.assign((size_t) count, Pattern());
        for (auto& p : c.patterns) decode(in.readString(), p, drumRows.load());
        c.curPattern = jlimit(0, count - 1, c.curPattern);
    }
    void selectPattern(int n)
    {
        const ScopedLock lock(patLock);
        if (n < 0 || n >= (int) patterns.size() || n == curPattern.load()) return;
        capture(patterns[(size_t) curPattern.load()]); curPattern = n; apply(patterns[(size_t) n]);
    }
    void addPattern(bool duplicate)
    {
        const ScopedLock lock(patLock);
        if ((int) patterns.size() >= MAXPAT) return;
        capture(patterns[(size_t) curPattern.load()]);
        patterns.reserve(MAXPAT);
        if (duplicate) patterns.push_back(patterns[(size_t) curPattern.load()]); else patterns.emplace_back();
        curPattern = (int) patterns.size() - 1; apply(patterns.back());
    }
    void deletePattern()
    {
        const ScopedLock lock(patLock);
        if (patterns.size() <= 1) return;
        patterns.erase(patterns.begin() + curPattern.load());
        curPattern = jmin(curPattern.load(), (int) patterns.size() - 1); apply(patterns[(size_t) curPattern.load()]);
    }
    String encode(const Pattern& p, int nd) const
    {
        MemoryOutputStream o;
        for (auto h : p.hits) o.writeInt64((int64) h);
        for (int l = 0; l < 5; ++l) for (int r = 0; r < nd; ++r) for (auto v : p.lanes[l][r]) o.writeByte((char) v);
        return o.getMemoryBlock().toBase64Encoding();
    }
    static void decode(const String& text, Pattern& p, int nd)
    {
        MemoryBlock m;
        if (!m.fromBase64Encoding(text)) return;
        MemoryInputStream in(m, false);
        for (auto& h : p.hits) h = (uint64) in.readInt64();
        for (int l = 0; l < 5; ++l) for (int r = 0; r < nd; ++r) for (auto& v : p.lanes[l][r])
            if (!in.isExhausted()) v = jlimit(laneLo[l], laneHi[l], (int) (uint8) in.readByte());
    }

    Arp() : AudioProcessor(BusesProperties().withOutput("Out", AudioChannelSet::stereo(), true)),
            params(*this, nullptr, "P", layout())
    {
        for (int i = 0; i < STEPS; ++i) { aon[i] = bit(24); atie[i] = 0; amute[i] = 0; const int r[] = {0,4,7}; mask[i] = 1 << r[i % 3]; vel[i] = 100; tie[i] = 0;
            gtr[i] = i % 8 == 0 || i % 8 == 2 || i % 8 == 6 ? 128 : i % 8 == 3 || i % 8 == 5 ? 64 : 0; }
        for (auto& c : barChord) c = 0;
        for (int i = 0; i < STEPS; ++i) { pan[i] = 64; slide[i] = 0; }
        for (auto& d : drum) d = 0;
        for (int r = 0; r < DRUMS; ++r) drumNote[r] = jmin(127, 36 + r);
        resetLanes();
        for (auto& p : gPos) p = 0.0;
        formats.addDefaultFormats();
        if (auto xml = parseXML(dataDir().getChildFile("plugins.xml"))) known.recreateFromXml(*xml);
        chord.reserve(256); pending.reserve(256); voices.reserve(512); work.reserve(256);
        for (int i = 0; i < PARTS; ++i) { pMute[i] = i == P_GTR || i == P_CHORD; pSolo[i] = false; pSynth[i] = true; pVol[i] = 80; }
        for (int i = 0; i < STEPS; ++i) { bass[i] = 0; btie[i] = 0; }
        patterns.reserve(MAXPAT);
        for (auto& l : loops) l.guard = &loopGuard;
        loadMap();
        startTimerHz(20);
    }

    static AudioProcessorValueTreeState::ParameterLayout layout()
    {
        AudioProcessorValueTreeState::ParameterLayout l;
        auto choice = [&](const char* id, const StringArray& s, int d)
            { l.add(std::make_unique<AudioParameterChoice>(ParameterID{id,1}, id, s, d)); };
        auto num = [&](const char* id, int lo, int hi, int d)
            { l.add(std::make_unique<AudioParameterInt>(ParameterID{id,1}, id, lo, hi, d)); };
        choice("speed", speeds, 10); choice("filter", filters, 0); num("humsep", 0, 50, 10); num("humvel", 0, 30, 8);
        num("release", 1, 80, 20); num("position", 1, 3, 1); choice("meter", meters, 2); choice("arpmode", modes, 0);
        num("length", 1, STEPS, 8); num("octaves", 1, 4, 1); num("baseoct", 0, 8, 3); num("gate", 5, 100, 80);
        num("strum", 0, 100, 0); num("strumms", 0, 80, 25); num("human", 0, 30, 5);
        choice("start", starts, 0);
        l.add(std::make_unique<AudioParameterBool>(ParameterID{"sens",1}, "sens", false)); choice("section", sections, 0); num("shuffle", 0, 100, 0);
        l.add(std::make_unique<AudioParameterBool>(ParameterID{"hold",1}, "hold", false));
        return l;
    }
    std::atomic<int> gCount { 0 };              // 0 = regular grid
    std::atomic<double> gPos[STEPS], gLen { 4.0 };
    String gName;
    double stepStart(long long k, double len, double shuffle) const
    {
        const long long n = gCount.load();
        if (n <= 0) return k * len + ((k & 1) ? shuffle : 0.0);
        long long c = k / n, i = k % n;
        if (i < 0) { i += n; --c; }
        return c * gLen.load() + gPos[i].load();
    }
    long long stepAtTime(double rel, double len, double shuffle) const
    {
        const int n = gCount.load();
        if (n <= 0) { auto k = (long long) std::floor(rel / len); return rel < stepStart(k, len, shuffle) ? k - 1 : k; }
        const double L = gLen.load(), c = std::floor(rel / L), x = rel - c * L;
        int i = -1;
        while (i + 1 < n && gPos[i + 1].load() <= x + 1e-9) ++i;
        return (long long) c * n + i;
    }
    // hosted VST3 instrument
    AudioPluginFormatManager formats;
    KnownPluginList known;
    // one hosted instrument per part (the loop part has none)
    struct Host
    {
        std::unique_ptr<AudioPluginInstance> inst;
        std::unique_ptr<InstWindow> window;   // declared after inst: destroyed first
        String wantedDesc, wantedState;
    };
    Host host[PARTS];
    std::atomic<bool> hasInst[PARTS] {};
    MidiBuffer partMidi[PARTS];
    SpinLock instLock;
    AudioBuffer<float> instAudio;
    std::shared_ptr<int> alive = std::make_shared<int>(0);
    int block = 512;

    static File dataDir()
    {
        auto d = File::getSpecialLocation(File::userDocumentsDirectory).getChildFile("SAHRA ARP");
        d.createDirectory(); return d;
    }
    void prepareInst(AudioPluginInstance& p)
    {
        p.setRateAndBufferSizeDetails(sampleRate, block);
        p.prepareToPlay(sampleRate, block);
        instAudio.setSize(jmax(2, instAudio.getNumChannels(), p.getTotalNumInputChannels(), p.getTotalNumOutputChannels()), block);
    }
    void updateLatency()
    {
        int worst = 0;
        for (auto& h : host) if (h.inst != nullptr) worst = jmax(worst, h.inst->getLatencySamples());
        setLatencySamples(worst);
    }
    void loadInstrument(int part, const PluginDescription& d, const String& state64 = {})
    {
        formats.createPluginInstanceAsync(d, sampleRate, block,
            [this, part, weak = std::weak_ptr<int>(alive), state64](std::unique_ptr<AudioPluginInstance> p, const String&)
            {
                if (weak.expired() || p == nullptr) return;
                MemoryBlock m;
                if (m.fromBase64Encoding(state64) && m.getSize() > 0) p->setStateInformation(m.getData(), (int) m.getSize());
                auto& h = host[part];
                h.window.reset();
                std::unique_ptr<AudioPluginInstance> old;
                {
                    const SpinLock::ScopedLockType l(instLock);
                    prepareInst(*p);
                    old = std::move(h.inst); h.inst = std::move(p); hasInst[part] = true;
                }
                if (state64.isEmpty()) pSynth[part] = false;   // newly chosen: play through it
                h.wantedDesc.clear(); h.wantedState.clear();
                updateLatency();
            });
    }
    void removeInstrument(int part)
    {
        auto& h = host[part];
        h.window.reset();
        std::unique_ptr<AudioPluginInstance> old;
        { const SpinLock::ScopedLockType l(instLock); old = std::move(h.inst); hasInst[part] = false; }
        h.wantedDesc.clear(); h.wantedState.clear(); updateLatency();
    }
    void openInstrument(int part)
    {
        auto& h = host[part];
        if (h.inst == nullptr) return;
        if (h.window != nullptr) { h.window->setVisible(true); h.window->toFront(true); return; }
        auto* ed = h.inst->hasEditor() ? h.inst->createEditorIfNeeded() : nullptr;
        if (ed == nullptr) ed = new GenericAudioProcessorEditor(*h.inst);
        h.window = std::make_unique<InstWindow>(String(partName[part]) + " - " + h.inst->getName(), ed);
    }
    void renderInstruments(int n)
    {
        const SpinLock::ScopedTryLockType l(instLock);
        if (!l.isLocked()) return;
        for (int part = 0; part < PARTS; ++part)
        {
            auto* inst = host[part].inst.get();
            if (inst == nullptr) continue;
            instAudio.setSize(instAudio.getNumChannels(), n, false, false, true);
            instAudio.clear();
            instMidi.clear();
            for (const auto e : partMidi[part])
            {
                auto m = e.getMessage();
                if (m.isControllerOfType(10) && part == P_ARP) continue;
                if (m.getChannel() > 0) m.setChannel(1);
                instMidi.addEvent(m, e.samplePosition);
            }
            inst->setPlayHead(getPlayHead());
            inst->processBlock(instAudio, instMidi);
            if (part == P_ARP && instAudio.getNumChannels() > 1)   // arp pan lane
            {
                int from = 0;
                auto balance = [&](int to)
                {
                    if (to <= from) return;
                    const float left = panNow <= 64 ? 1.0f : (127 - panNow) / 63.0f, right = panNow >= 64 ? 1.0f : panNow / 64.0f;
                    instAudio.applyGain(0, from, to - from, left); instAudio.applyGain(1, from, to - from, right); from = to;
                };
                for (const auto e : partMidi[part]) if (e.getMessage().isControllerOfType(10))
                { balance(e.samplePosition); panNow = e.getMessage().getControllerValue(); }
                balance(n);
            }
            for (int c = 0; c < 2; ++c) desk.part[part].addFrom(c, 0, instAudio, jmin(c, instAudio.getNumChannels() - 1), 0, n);
        }
    }
    MidiBuffer instMidi;
    int get(const char* id) const { return (int) params.getRawParameterValue(id)->load(); }

    void prepareToPlay(double sr, int size) override
    {
        sampleRate = sr; block = size; synth.prepare(sr); desk.prepare(sr, size); reset();
        for (auto& m : partMidi) m.ensureSize(4096);
        const SpinLock::ScopedLockType l(instLock);
        for (auto& h : host) if (h.inst != nullptr) prepareInst(*h.inst);
    }
    void releaseResources() override { reset(); }
    void reset() override
    {
        chord.clear(); pending.clear(); voices.clear(); synth.reset(); lastChordKey = -1; loopGain = 0;
        std::fill(std::begin(down), std::end(down), false);
        freeP = origin = lastP = loopStart = loopAnchor = 0; playingLoop = -1; run = false; wasRunning = false; lastStep = -1; counter = 0; playStep = -1;
    }

    void processBlock(AudioBuffer<float>& audio, MidiBuffer& midi) override
    {
        audio.clear();
        MidiBuffer out;
        for (auto& m : partMidi) m.clear();
        double bpm = 120.0, hostP = 0.0; bool playing = false;
        if (auto* ph = getPlayHead())
            if (auto pos = ph->getPosition())
            {
                bpm = pos->getBpm().orFallback(120.0);
                hostP = pos->getPpqPosition().orFallback(0.0);
                playing = pos->getIsPlaying();
            }

        const int meter = get("meter");
        const double len = speedLen[get("speed")];
        const double beat = 4.0 / meterDen[meter];
        const double bar = beat * meterNum[meter];
        barPpq = bar;
        const double shuffle = get("shuffle") / 100.0 * len * 0.5;
        const bool hold = get("hold") != 0;
        ppqPerMs = bpm / 60000.0;
        bpmNow = bpm;
        const int numSamples = audio.getNumSamples();
        desk.begin(numSamples);
        for (auto& v : voices) if (!audible(v.part)) v.offAt = -1.0e18;   // muted: stop its notes
        const SpinLock::ScopedTryLockType loopLock(loopGuard);
        const bool loopOn = audible(P_LOOP);
        const SpinLock::ScopedTryLockType sampleLock(samples.lock);
        const double inc = bpm / (60.0 * sampleRate);

        if (playing != wasPlaying)
        {
            flush(out, 0); wasPlaying = playing; lastStep = -1; freeP = 0;
            origin = playing ? std::floor(hostP / bar) * bar : 0.0;
            lastP = playing ? hostP : 0.0;
            if (!pending.empty()) { chord = pending; pending.clear(); }
            if (!playing)   // transport stopped: drop notes that are only latched
                chord.erase(std::remove_if(chord.begin(), chord.end(), [this](const Note& n) { return !down[n.number]; }), chord.end());
        }
        if (wasHold && !hold)   // hold switched off: keep only physically held keys
        {
            auto released = [this](const Note& n) { return !down[n.number]; };
            chord.erase(std::remove_if(chord.begin(), chord.end(), released), chord.end());
            pending.erase(std::remove_if(pending.begin(), pending.end(), released), pending.end());
        }
        wasHold = hold;

        const bool running = run.load();
        if (running != wasRunning)
        {
            flush(out, 0); wasRunning = running; lastStep = -1; pending.clear(); lastBarSeen = -1;
            if (running) { origin = loopStart = loopAnchor = playing ? std::floor(hostP / bar) * bar : freeP; }
            else chord.erase(std::remove_if(chord.begin(), chord.end(), [this](const Note& n) { return !down[n.number]; }), chord.end());
        }
        auto it = midi.begin();
        for (int i = 0; i < audio.getNumSamples(); ++i)
        {
            const double p = playing ? hostP + i * inc : freeP;
            if (!playing) freeP += inc;
            if (p < lastP - 0.001) { flush(out, i); origin = std::floor(p / bar) * bar; lastStep = -1; }  // loop/jump
            lastP = p;

            for (; it != midi.end() && (*it).samplePosition <= i; ++it)
            {
                const auto m = (*it).getMessage();
                if (control(m)) continue;
                if (m.isNoteOn())
                {
                    const bool fresh = std::none_of(std::begin(down), std::end(down), [](bool b) { return b; });
                    Note n { m.getNoteNumber(), m.getChannel(), m.getVelocity() };
                    down[n.number] = true; n.order = ++orderCount;
                    if (fresh)   // new chord: start on the next beat
                    {
                        pending.clear();
                        startAt = p;
                        const int q = get("start");
                        const double unit = q == 0 ? beat : q == 1 ? 1.0 : q == 2 ? 2.0 : bar;
                        if (playing || !chord.empty())
                        {
                            const double base = playing ? std::floor(p / bar) * bar : origin + std::floor((p - origin) / bar) * bar;
                            const double prev = base + std::floor((p - base) / unit) * unit;
                            startAt = (p - prev < beat * 0.15) ? prev : jmin(prev + unit, base + bar);
                        }
                        if (get("section") == 2 && playing) startAt = p;   // drums follow the drawn note exactly
                        add(pending, n);
                    }
                    else add(pending.empty() ? chord : pending, n);
                }
                else if (m.isNoteOff())
                {
                    down[m.getNoteNumber()] = false;
                    if (!hold)
                    {
                        remove(chord, m.getNoteNumber()); remove(pending, m.getNoteNumber());
                        if (chord.empty()) flush(out, i);
                    }
                }
                else
                {
                    if (m.isAllNotesOff() || m.isAllSoundOff())
                    { flush(out, i); chord.clear(); pending.clear(); std::fill(std::begin(down), std::end(down), false); }
                    out.addEvent(m, i);
                    for (auto& pm : partMidi) pm.addEvent(m, i);
                }
            }

            if (run.load() && chord.empty() && pending.empty()) autoChord();   // START without keys: keep the last chord
            if (const int next = queued.load(); next >= 0)
            {
                const long long barNow = chord.empty() ? -1 : (long long) std::floor((p - origin) / bar + 1.0e-6);
                if (chord.empty() || (barNow != lastBarSeen && lastBarSeen >= 0))   // on the next bar line
                {
                    if (switchScene(next))
                    {
                        queued = -1;
                        if (!chord.empty()) { origin += (double) barNow * bar; lastStep = -1; lastBarSeen = 0; lastChordKey = -1; }
                    }
                }
                else lastBarSeen = barNow;
            }
            else lastBarSeen = chord.empty() ? -1 : (long long) std::floor((p - origin) / bar + 1.0e-6);
            // intro, fills and ending play once (unless SHIFT is on for writing)
            if (const int now = scene.load(); !chord.empty() && queued.load() < 0 && !shift.load() && (now == S_INTRO || now >= S_FILL1))
            {
                const int slotNo = sampleSlot(now), repeat = samples.slot[slotNo].mode.load();
                const double once = bar * std::ceil(stepStart(seqLength(), len, shuffle) / bar - 1.0e-6) * (repeat == SampleBank::TWICE ? 2 : 1);
                if (repeat != SampleBank::LOOP && p - origin >= once - 1.0e-6)
                {
                    if (now == S_END) { flush(out, i); run = false; wasRunning = false; chord.clear(); pending.clear(); switchScene(lastVar.load()); }
                    else if (switchScene(lastVar.load())) { origin += once; lastStep = -1; lastBarSeen = 0; lastChordKey = -1; }
                }
            }

            if (!pending.empty() && p >= startAt)
            {
                flush(out, i); chord = pending; pending.clear();
                if (!run.load() && !(get("section") == 2 && playing)) origin = loopStart = startAt;
                lastStep = -1; counter = 0;
                if (get("section") == 2 && playing)   // a note starting mid-step waits for the next step
                {
                    const auto k = stepAtTime(p - origin, len, shuffle);
                    if (p - origin - stepStart(k, len, shuffle) > 0.06) lastStep = k;
                }
            }

            sendDue(out, i, p);

            // the scene's own loop; a scene without one keeps the loop that is already playing
            if (loopLock.isLocked())
            {
                const int now = scene.load(), var = lastVar.load();
                int want = loops[now].ready.getNumSamples() > 0 ? now : playingLoop >= 0 ? playingLoop : var;
                if (chord.empty()) { want = loops[now].ready.getNumSamples() > 0 ? now : var; loopAnchor = 0; }
                if (want != playingLoop)
                {
                    if (!chord.empty() && playingLoop >= 0) { loopAnchor = loopStart = origin; loopGain = 0; }   // start the new loop from its top
                    playingLoop = want;
                }
            }
            loopGain += ((loopOn && !chord.empty() ? 1.0f : 0.0f) - loopGain) * 0.004f;
            const int loopLen = loopLock.isLocked() && playingLoop >= 0 ? loops[playingLoop].ready.getNumSamples() : 0;
            if (loopLen > 0 && loopGain > 0.001f)
            {
                auto& track = loops[playingLoop];
                const double beats = track.beats.load();
                double phase = std::fmod(playing ? p - loopAnchor : p - loopStart, beats) / beats;
                if (phase < 0) phase += 1.0;
                const double x = phase * loopLen; const int k = (int) x % loopLen; const float f = (float) (x - std::floor(x));
                const float g = loopGain * 0.8f;
                for (int c = 0; c < 2; ++c)
                    desk.part[P_LOOP].addSample(c, i, g * (track.ready.getSample(c, k) * (1 - f) + track.ready.getSample(c, (k + 1) % loopLen) * f));
            }
            followScene(run.load() || !chord.empty());
            if (sampleLock.isLocked() && loopOn) samples.render(desk.part[P_LOOP], i, sampleRate);
            float tone[PARTS];
            synth.render(tone);
            for (int part = 0; part < PARTS; ++part) { desk.part[part].addSample(0, i, tone[part]); desk.part[part].addSample(1, i, tone[part]); }

            if (chord.empty()) { playStep = -1; playSlot = -1; lastChordKey = -1; continue; }
            const double rel = p - origin;
            const auto step = stepAtTime(rel, len, shuffle);
            auto startOf = [&](long long k) { return stepStart(k, len, shuffle); };
            if (step >= 0 && step != lastStep)
            {
                lastStep = step;
                trigger(out, i, (int) (step % seqLength()), origin + startOf(step), startOf(step + 1) - startOf(step), len);
                sendDue(out, i, p);
            }
            if (audible(P_CHORD)) { chordStep(p, origin, bar); sendDue(out, i, p); }
        }
        midi.swapWith(out);
        renderInstruments(numSamples);
        desk.process(audio, bpm, pVol);
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "SAHRA ARRANGER"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return true; }
    double getTailLengthSeconds() const override { return 6.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const String getProgramName(int) override { return {}; }
    void changeProgramName(int, const String&) override {}

    void getStateInformation(MemoryBlock& d) override
    {
        auto state = params.copyState();
        for (int i = 0; i < STEPS; ++i)
        {
            state.setProperty("m" + String(i), mask[i].load(), nullptr);
            state.setProperty("ao" + String(i), (int64) aon[i].load(), nullptr);
            state.setProperty("at" + String(i), (int64) atie[i].load(), nullptr);
            state.setProperty("am" + String(i), (int64) amute[i].load(), nullptr);
            if (i < BARS) state.setProperty("c" + String(i), barChord[i].load(), nullptr);
            state.setProperty("v" + String(i), vel[i].load(), nullptr);
            state.setProperty("t" + String(i), tie[i].load(), nullptr);
            state.setProperty("g" + String(i), gtr[i].load(), nullptr);
            state.setProperty("pn" + String(i), pan[i].load(), nullptr);
            state.setProperty("sl" + String(i), slide[i].load(), nullptr);
        }
        for (int i = 0; i < STEPS; ++i) state.setProperty("d" + String(i), (int64) drum[i].load(), nullptr);
        const int nd = drumRows.load();
        state.setProperty("drows", nd, nullptr);
        {
            const ScopedLock lock(patLock);
            state.setProperty("pats", (int) patterns.size(), nullptr);
            state.setProperty("pcur", curPattern.load(), nullptr);
            auto now = std::make_unique<Pattern>(); capture(*now);
            for (int i = 0; i < (int) patterns.size(); ++i)
                state.setProperty("pat" + String(i), encode(i == curPattern.load() ? *now : patterns[(size_t) i], nd), nullptr);
        }
        for (int r = 0; r < nd; ++r) state.setProperty("dn" + String(r), drumNote[r].load(), nullptr);
        for (int r = 0; r < nd; ++r)
        { StringArray v; for (auto& x : dvel[r]) v.add(String(x.load())); state.setProperty("dv" + String(r), v.joinIntoString(" "), nullptr); }
        for (int n = 1; n < 5; ++n) for (int r = 0; r < nd; ++r)
        { StringArray v; for (int i = 0; i < STEPS; ++i) v.add(String(lane(n, r, i).load())); state.setProperty("l" + String(n) + "_" + String(r), v.joinIntoString(" "), nullptr); }
        state.setProperty("dmute", (int64) dmute.load(), nullptr); state.setProperty("dsolo", (int64) dsolo.load(), nullptr);
        state.setProperty("gName", gName, nullptr);
        state.setProperty("gCount", gCount.load(), nullptr);
        state.setProperty("gLen", gLen.load(), nullptr);
        for (int i = 0; i < STEPS; ++i) state.setProperty("p" + String(i), gPos[i].load(), nullptr);
        state.removeProperty("instDesc", nullptr); state.removeProperty("instState", nullptr);   // old single-instrument keys
        for (int i = 0; i < PARTS; ++i)
        {
            String desc = host[i].wantedDesc, st = host[i].wantedState;
            if (auto* inst = host[i].inst.get())
            {
                MemoryBlock m; inst->getStateInformation(m); st = m.toBase64Encoding();
                if (auto dx = inst->getPluginDescription().createXml()) desc = dx->toString();
            }
            state.setProperty("instDesc" + String(i), desc, nullptr);
            state.setProperty("instState" + String(i), st, nullptr);
        }
        for (int i = 0; i < PARTS; ++i)
        {
            state.setProperty("mx" + String(i), (pMute[i] ? 1 : 0) + (pSolo[i] ? 2 : 0) + (pSynth[i] ? 4 : 0), nullptr);
            state.setProperty("mv" + String(i), pVol[i].load(), nullptr);
        }
        for (int i = 0; i < STEPS; ++i) state.setProperty("b" + String(i), bass[i].load() + 100 * btie[i].load(), nullptr);
        state.setProperty("bfollow", bassFollow.load(), nullptr); state.setProperty("chmode", chordMode.load(), nullptr);
        state.setProperty("desk", desk.save(), nullptr);
        for (int i = 0; i < SampleBank::SLOTS; ++i)
        {
            state.setProperty("smp" + String(i), samples.slot[i].path, nullptr);
            state.setProperty("smm" + String(i), samples.slot[i].mode.load(), nullptr);
            state.setProperty("smv" + String(i), samples.slot[i].volume.load(), nullptr);
        }
        {
            const ScopedLock lock(patLock);
            state.setProperty("scene", scene.load(), nullptr);
            for (int k = 0; k < SCENES; ++k)
                state.setProperty("sc" + String(k), k == scene.load() ? String() : encodeScene(scenes[k]), nullptr);
        }
        state.removeProperty("loopFile", nullptr); state.removeProperty("loopBeats", nullptr);   // old single loop
        for (int k = 0; k < SCENES; ++k)
        { state.setProperty("lp" + String(k), loops[k].path, nullptr); state.setProperty("lb" + String(k), loops[k].beats.load(), nullptr); }
        if (auto x = state.createXml()) copyXmlToBinary(*x, d);
    }
    void setStateInformation(const void* data, int size) override
    {
        if (auto x = getXmlFromBinary(data, size))
        {
            auto state = ValueTree::fromXml(*x);
            for (int i = 0; i < STEPS; ++i)
            {
                mask[i] = (int) state.getProperty("m" + String(i), 0);
                aon[i] = (uint64) (int64) state.getProperty("ao" + String(i), (int64) bit(24));   // older presets: plain arp
                atie[i] = (uint64) (int64) state.getProperty("at" + String(i), 0);
                amute[i] = (uint64) (int64) state.getProperty("am" + String(i), 0);
                if (i < BARS) barChord[i] = (int) state.getProperty("c" + String(i), 0);
                vel[i] = (int) state.getProperty("v" + String(i), 100);
                tie[i] = (int) state.getProperty("t" + String(i), 0);
                gtr[i] = (int) state.getProperty("g" + String(i), 0);
                pan[i] = (int) state.getProperty("pn" + String(i), 64);
                slide[i] = (int) state.getProperty("sl" + String(i), 0);
            }
            for (int i = 0; i < STEPS; ++i) drum[i] = (uint64) (int64) state.getProperty("d" + String(i), 0);
            // presets saved before editable rows had 18 rows from note 36
            drumRows = jlimit(1, DRUMS, (int) state.getProperty("drows", 18));
            for (int r = 0; r < DRUMS; ++r) drumNote[r] = jlimit(0, 127, (int) state.getProperty("dn" + String(r), jmin(127, 36 + r)));
            for (int r = 0; r < DRUMS; ++r)
            {
                auto v = StringArray::fromTokens(state.getProperty("dv" + String(r)).toString(), false);
                for (int i = 0; i < STEPS; ++i) dvel[r][i] = i < v.size() ? v[i].getIntValue() : 100;
            }
            for (int n = 1; n < 5; ++n) for (int r = 0; r < DRUMS; ++r)
            {
                auto v = StringArray::fromTokens(state.getProperty("l" + String(n) + "_" + String(r)).toString(), false);
                for (int i = 0; i < STEPS; ++i) lane(n, r, i) = i < v.size() ? v[i].getIntValue() : laneDef[n];
            }
            {
                const ScopedLock lock(patLock);
                const int count = jlimit(1, MAXPAT, (int) state.getProperty("pats", 1));
                patterns.assign((size_t) count, Pattern());
                curPattern = jlimit(0, count - 1, (int) state.getProperty("pcur", 0));
                for (int i = 0; i < count; ++i) decode(state.getProperty("pat" + String(i)).toString(), patterns[(size_t) i], drumRows.load());
                if (state.hasProperty("pats")) apply(patterns[(size_t) curPattern.load()]);
            }
            dmute = (uint64) (int64) state.getProperty("dmute", 0); dsolo = (uint64) (int64) state.getProperty("dsolo", 0);
            gName = state.getProperty("gName").toString();
            gLen = (double) state.getProperty("gLen", 4.0);
            for (int i = 0; i < STEPS; ++i) gPos[i] = (double) state.getProperty("p" + String(i), 0.0);
            gCount = (int) state.getProperty("gCount", 0);
            params.replaceState(state);
            const int saved = jlimit(0, PARTS - 1, get("section"));
            const bool external = state.getProperty("instDesc").toString().isNotEmpty();
            for (int i = 0; i < PARTS; ++i)
            {   // presets without a mixer: only the saved section plays, as before
                const int def = (i == saved ? 0 : 1) + (i == saved && external ? 0 : 4);
                const int f = (int) state.getProperty("mx" + String(i), def);
                pMute[i] = (f & 1) != 0; pSolo[i] = (f & 2) != 0; pSynth[i] = (f & 4) != 0;
                pVol[i] = jlimit(0, 100, (int) state.getProperty("mv" + String(i), 80));
            }
            for (int i = 0; i < STEPS; ++i) { const int b = (int) state.getProperty("b" + String(i), 0); bass[i] = b % 100; btie[i] = b / 100; }
            bassFollow = (bool) state.getProperty("bfollow", true); chordMode = (int) state.getProperty("chmode", 0);
            desk.restore(state.getProperty("desk").toString());
            for (int i = 0; i < SampleBank::SLOTS; ++i)
            {
                samples.clear(i);
                const String file = state.getProperty("smp" + String(i)).toString();
                if (file.isNotEmpty() && !(File(file).existsAsFile() && samples.load(i, File(file)))) samples.slot[i].path = file;
                samples.slot[i].mode = jlimit(0, 2, (int) state.getProperty("smm" + String(i), 0));
                samples.slot[i].volume = jlimit(0, 100, (int) state.getProperty("smv" + String(i), 80));
            }
            {   // older presets have no scenes: their notes become variation 1
                const ScopedLock lock(patLock);
                queued = -1; pendingLen = 0;
                scene = jlimit(0, SCENES - 1, (int) state.getProperty("scene", S_VAR1));
                lastVar = scene >= S_VAR1 && scene < S_FILL1 ? scene.load() : S_VAR1;
                for (int k = 0; k < SCENES; ++k) decodeScene(state.getProperty("sc" + String(k)).toString(), scenes[k]);
            }
            const bool oneLoop = !state.hasProperty("lp0");   // older presets had a single loop
            for (int k = 0; k < SCENES; ++k)
            {
                loops[k].clear();
                if (oneLoop && k != (int) state.getProperty("scene", S_VAR1)) continue;
                const String file = state.getProperty(oneLoop ? String("loopFile") : "lp" + String(k)).toString();
                const int beats = (int) state.getProperty(oneLoop ? String("loopBeats") : "lb" + String(k), 0);
                if (file.isEmpty()) continue;
                if (File(file).existsAsFile() && loops[k].load(File(file))) { if (beats > 0) loops[k].beats = beats; }
                else loops[k].path = file;
            }
            for (int i = 0; i < P_LOOP; ++i)
            {
                const bool old = !state.hasProperty("instDesc0");   // one instrument: give it to the saved section
                if (old && (i != saved || !external)) continue;
                const String desc = state.getProperty(old ? String("instDesc") : "instDesc" + String(i)).toString();
                const String data = state.getProperty(old ? String("instState") : "instState" + String(i)).toString();
                removeInstrument(i);
                host[i].wantedDesc = desc; host[i].wantedState = data;
                PluginDescription pd;
                if (auto dx = parseXML(desc))
                    if (pd.loadFromXml(*dx)) loadInstrument(i, pd, data);
            }
        }
    }

private:
    struct Note { int number, channel, velocity, order = 0; };
    std::vector<Note> work;
    int orderCount = 0;
    struct Voice { int note, channel, velocity; double onAt, offAt; bool on; int part; bool strum, internal; };
    int emitPart = 0; bool emitStrum = false; long long lastChordKey = -1, lastEighth = -1;
    std::vector<Note> chord, pending;
    std::vector<Voice> voices;
    bool down[128] {};
    Random random;
    double sampleRate = 44100, freeP = 0, origin = 0, lastP = 0, startAt = 0;
    long long lastStep = -1;
    int counter = 0;
    bool wasPlaying = false, wasHold = false, porta = false, wasRunning = false;
    long long lastBarSeen = -1;
    double loopStart = 0;
    int lastId = -1;
    int lastPan = 64, panNow = 64, ccChannel = 1;

    static void remove(std::vector<Note>& v, int n)
    { v.erase(std::remove_if(v.begin(), v.end(), [n](const Note& x) { return x.number == n; }), v.end()); }
    static void add(std::vector<Note>& v, const Note& n)
    {
        remove(v, n.number); v.push_back(n);
        std::sort(v.begin(), v.end(), [](const Note& a, const Note& b) { return a.number < b.number; });
    }
    void send(MidiBuffer& out, int part, const MidiMessage& m, int i)
    { out.addEvent(m, i); partMidi[part].addEvent(m, i); }
    void flush(MidiBuffer& out, int i)
    {
        for (auto& v : voices) if (v.on) { if (!v.internal) send(out, v.part, MidiMessage::noteOff(v.channel, v.note), i); }
        voices.clear(); synth.releaseAll(); lastChordKey = -1;
        if (lastPan != 64) { send(out, P_ARP, MidiMessage::controllerEvent(ccChannel, 10, 64), i); lastPan = 64; }
        if (porta) { send(out, P_ARP, MidiMessage::controllerEvent(ccChannel, 65, 0), i); porta = false; }
    }
    void sendDue(MidiBuffer& out, int i, double p)
    {
        for (size_t k = 0; k < voices.size();)
        {
            auto& v = voices[k];
            if (v.on && p >= v.offAt)
            {
                if (v.internal) synth.off(v.part, v.note); else send(out, v.part, MidiMessage::noteOff(v.channel, v.note), i);
                voices.erase(voices.begin() + (long) k); continue;
            }
            if (!v.on && p >= v.onAt)
            {
                v.internal = pSynth[v.part].load();
                if (v.internal) synth.on(v.part, v.note, v.velocity, v.strum);
                else if (const int scaled = hasInst[v.part] ? v.velocity : v.velocity * pVol[v.part].load() / 80; scaled > 0)
                    send(out, v.part, MidiMessage::noteOn(v.channel, v.note, (uint8) jmin(127, scaled)), i);
                v.on = true;
            }
            ++k;
        }
    }
    double ppqPerMs = 0.002, barPpq = 4.0;
    void emit(int note, int channel, int velocity, double on, double off, double shared = -1.0)
    {
        if (note < 0 || note > 127) return;
        const double h = shared >= 0 ? shared : get("human") * ppqPerMs * random.nextDouble();
        for (auto& old : voices) if (old.note == note && old.part == emitPart) old.offAt = jmin(old.offAt, on + h);
        ignoreUnused(channel);
        voices.push_back({ note, partChannel[emitPart], jlimit(1, 127, velocity + random.nextInt(get("humvel") + 1) - get("humvel") / 2),
                           on + h, jmax(off, on + h + 0.02), false, emitPart, emitStrum, false });
    }
public:
    std::atomic<int> lastGuitar { 1 };   // last played guitar chord, coded like a chord slot (default C)
    // one guitar step, shared by playback and MIDI export; strings always keep their strum order
    template <class F> void guitarStep(Random& rnd, int bits, const int* str, double time, double ring, int v, double gap, F&& note)
    {
        auto stroke = [&](int lo, int hi, bool up, double end, int velocity)
        {
            double at = time;
            for (int k = 0; k <= hi - lo; ++k)
            {
                if (k > 0) at += gap * (1.0 + (rnd.nextDouble() * 2 - 1) * get("humsep") / 100.0);
                const int n = str[up ? hi - k : lo + k];
                if (n >= 0) note(n, velocity, at, end);
            }
        };
        for (int k = 0; k < 6; ++k)
            if (bits & (1 << k)) { int j = k; while (j < 5 && str[j] < 0) ++j; stroke(j, j, false, ring, v); }
        if (bits & 128)  stroke(0, 5, false, ring, v);
        if (bits & 64)   stroke(2, 5, true, ring, v * 85 / 100);
        if (bits & 256)  stroke(0, 5, false, time + 0.06, v * 90 / 100);
        if (bits & 512)  stroke(0, 3, false, ring, v);
        if (bits & 1024) stroke(2, 5, false, ring, v * 90 / 100);
        if (bits & 2048) stroke(3, 5, true, ring, v * 75 / 100);
        if (bits & 4096) stroke(0, 2, true, ring, v * 80 / 100);
        if (bits & 8192) stroke(2, 5, true, time + 0.06, v * 75 / 100);
    }
    // the guitar pattern once per filled chord slot (in slot order), or once with the last played chord
    MidiMessageSequence guitarSequence()
    {
        std::vector<int> chords;
        for (int i = 0; i < BARS; ++i) if (barChord[i].load() > 0) chords.push_back(barChord[i].load());
        if (chords.empty()) chords.push_back(lastGuitar.load());
        Random rnd;
        const double len = speedLen[get("speed")], ms = ppqPerMs, shuffle = get("shuffle") / 100.0 * len * 0.5;
        const int steps = seqLength(), spread = get("humvel");
        const double cycle = stepStart(steps, len, shuffle);
        struct E { int note, vel; double on, off; };
        std::vector<E> ev;
        for (size_t c = 0; c < chords.size(); ++c)
        {
            int str[6];
            voiceGuitar(chords[c] % 100 - 1, chords[c] / 100, get("position"), 12 * (get("baseoct") + 2), str);
            const double base = cycle * (double) c;
            for (int s = 0; s < steps; ++s)
            {
                const int bits = gtr[s].load();
                if (bits == 0) continue;
                const double time = base + stepStart(s, len, shuffle), h = get("human") * ms * rnd.nextDouble();
                guitarStep(rnd, bits, str, time, time + get("release") * 100.0 * ms, vel[s].load(), get("strumms") * ms / 5.0,
                    [&](int note, int velocity, double on, double off)
                    {
                        if (note > 127) return;
                        const int jitter = rnd.nextInt(spread + 1) - spread / 2;
                        ev.push_back({ note, jlimit(1, 127, velocity + jitter), on + h, jmin(jmax(off, on + h + 0.02), base + cycle) });
                    });
            }
        }
        std::stable_sort(ev.begin(), ev.end(), [](const E& x, const E& y) { return x.on < y.on; });
        MidiMessageSequence seq;
        for (size_t i = 0; i < ev.size(); ++i)
        {
            double off = ev[i].off;
            for (size_t j = i + 1; j < ev.size(); ++j)
                if (ev[j].note == ev[i].note) { off = jmin(off, ev[j].on); break; }
            const double onTick = std::round(ev[i].on * 960), offTick = std::round(off * 960);
            if (offTick <= onTick) continue;
            seq.addEvent(MidiMessage::noteOn(1, ev[i].note, (uint8) ev[i].vel), onTick);
            seq.addEvent(MidiMessage::noteOff(1, ev[i].note), offTick);
        }
        return seq;
    }
    // bass or chord part as MIDI: once per filled chord slot, otherwise once with the last chord
    MidiMessageSequence backingSequence(bool isBass)
    {
        std::vector<int> ids;
        for (int k = 0; k < BARS; ++k) if (barChord[k].load() > 0) ids.push_back(barChord[k].load() % 100 - 1);
        if (ids.empty()) ids.push_back(lastGuitar.load() % 100 - 1);
        const int m = get("meter"), steps = seqLength();
        const double len = speedLen[get("speed")], shuffle = get("shuffle") / 100.0 * len * 0.5;
        const double bar = meterNum[m] * 4.0 / meterDen[m], cycle = isBass ? stepStart(steps, len, shuffle) : bar;
        MidiMessageSequence seq;
        auto add = [&](int note, int velocity, double on, double off)
        {
            seq.addEvent(MidiMessage::noteOn(1, note, (uint8) velocity), std::round(on * 960));
            seq.addEvent(MidiMessage::noteOff(1, note), std::round(off * 960) - 1);
        };
        for (size_t c = 0; c < ids.size(); ++c)
        {
            const double base = cycle * (double) c;
            if (!isBass)
            {
                int tones[4]; const int n = chordTones(ids[c], tones);
                add(36 + ids[c] / 6, 90, base, base + bar);
                for (int k = 0; k < n; ++k) add(48 + ids[c] / 6 + tones[k], 90, base, base + bar);
                continue;
            }
            for (int st = 0; st < steps; ++st)
            {
                if (bass[st].load() == 0 || btie[st].load()) continue;
                int k = 1;
                while (st + k < steps && btie[st + k].load()) ++k;
                add(bassNote(bass[st].load() - 1, ids[c], bassFollow.load()), vel[st].load(),
                    base + stepStart(st, len, shuffle), base + stepStart(st + k, len, shuffle));
            }
        }
        return seq;
    }
private:
    // chord of the moment: newest held slot key, otherwise the held notes
    void currentChord(int& id, int& sel, int& slot) const
    {
        int pcs = 0, newest = -1;
        for (auto& c : chord) pcs |= 1 << (c.number % 12);
        id = detectChord(pcs, chord.front().number % 12); sel = 0; slot = -1;
        for (auto& c : chord)
        {
            const int k = c.number - KEY1;
            if (k >= 0 && k < BARS && barChord[k].load() > 0 && c.order > newest) { newest = c.order; slot = k; }
        }
        if (slot >= 0) { const int value = barChord[slot].load(); id = value % 100 - 1; sel = value / 100; }
    }
    static int chordTones(int id, int* out)   // semitones above the root
    {
        static const int iv[6][4] = {{0,4,7,-1},{0,3,7,-1},{0,4,7,10},{0,4,7,11},{0,3,7,10},{0,5,7,-1}};
        int n = 0;
        for (int k = 0; k < 4; ++k) if (iv[id % 6][k] >= 0) out[n++] = iv[id % 6][k];
        return n;
    }
public:
    static int bassNote(int row, int id, bool follow)   // row 0..23; written in C, follows the chord
    {
        if (!follow) return 36 + row;
        const int root = id / 6, q = id % 6;
        int r = row;
        if (r % 12 == 4) r += q == 1 || q == 4 ? -1 : q == 5 ? 1 : 0;
        if (r % 12 == 11 && (q == 2 || q == 4)) --r;
        return 36 + (root > 7 ? root - 12 : root) + r;
    }
private:
    void autoChord()
    {
        int slot = -1;
        for (int k = 0; k < BARS && slot < 0; ++k) if (barChord[k].load() > 0) slot = k;
        const int id = lastId >= 0 ? lastId : slot >= 0 ? barChord[slot].load() % 100 - 1 : 0;
        if (lastId < 0 && slot >= 0) { add(chord, { KEY1 + slot, 1, 100, ++orderCount }); return; }
        int tones[4]; const int count = chordTones(id, tones);
        for (int k = 0; k < count; ++k) add(chord, { 60 + id / 6 + tones[k], 1, 100, ++orderCount });
    }
    void chordStep(double p, double from, double bar)
    {
        int id, sel, slot; currentChord(id, sel, slot);
        const int mode = chordMode.load(), v = 90;
        const double rel = jmax(0.0, p - from);
        const long long unit = (long long) std::floor(rel / (mode == 0 ? bar : 0.5) + 1.0e-6);
        const long long key = unit * 1000 + id + mode * 100;
        if (key == lastChordKey) return;
        const bool newChord = lastChordKey < 0 || lastChordKey % 1000 != id + mode * 100;
        lastChordKey = key; shownChord = id + 1;
        emitPart = P_CHORD;
        if (mode == 4) { for (auto& x : voices) if (x.part == P_CHORD) x.offAt = jmin(x.offAt, p); return; }
        if (mode == 0)   // pad: hold the chord until the bar ends
        {
            emitStrum = false;
            for (auto& x : voices) if (x.part == P_CHORD) x.offAt = jmin(x.offAt, p);
            int tones[4]; const int n = chordTones(id, tones);
            const double end = from + (unit + 1) * bar - 0.01;
            emit(36 + id / 6, 1, v, p, end, 0.0);
            for (int k = 0; k < n; ++k) emit(48 + id / 6 + tones[k], 1, v, p, end, 0.0);
            return;
        }
        static const char* pattern[] = { "D.D.D.D.", "DUDUDUDU", "D.DU.UDU" };
        const char c = pattern[jlimit(0, 2, mode - 1)][unit % 8];
        if (newChord) for (auto& x : voices) if (x.part == P_CHORD) x.offAt = jmin(x.offAt, p);
        if (c == '.') return;
        emitStrum = true;
        int str[6];
        voiceGuitar(id, sel, get("position"), 48, str);
        double at = p;
        for (int k = 0; k < 6; ++k)
        {
            const int note = str[c == 'U' ? 5 - k : k];
            if (note < 0 || (c == 'U' && k > 3)) continue;
            emit(note, 1, c == 'U' ? v * 75 / 100 : v, at, p + bar, 0.0);
            at += 10.0 * ppqPerMs;
        }
        emitStrum = false;
    }
    void trigger(MidiBuffer& out, int i, int s, double time, double stepLen, double len)
    {
        playStep = s;
        emitStrum = false;
        if (audible(P_DRUM))
        {
            emitPart = P_DRUM;
            const uint64 solo = dsolo.load(), bits = drum[s].load() & ~dmute.load() & (solo ? solo : ~(uint64) 0);
            for (int r = 0; r < drumRows.load(); ++r)
            {
                if (!(bits & bit(r)) || random.nextInt(100) >= lane(2, r, s).load()) continue;
                const int reps = lane(1, r, s).load();
                const double part = stepLen / reps, t = time + stepLen * lane(3, r, s).load() / 100.0;
                for (int k = 0; k < reps; ++k)
                    emit(drumNote[r].load(), 1, lane(0, r, s).load(), t + k * part, t + k * part + part * get("gate") * lane(4, r, s).load() / 10000.0);
            }
        }
        int id, sel, slot; currentChord(id, sel, slot);
        playSlot = slot; lastId = id; shownChord = id + 1;
        if (audible(P_BASS) && bass[s].load() > 0 && !btie[s].load())
        {
            emitPart = P_BASS;
            int k = 0;
            while (s + k + 1 < seqLength() && btie[s + k + 1].load()) ++k;
            emit(bassNote(bass[s].load() - 1, id, bassFollow.load()), 1, vel[s].load(), time, time + stepLen + k * len - 0.01);
        }
        if (audible(P_GTR) && gtr[s].load() != 0)
        {
            emitPart = P_GTR;
            const int gv = get("sens") ? vel[s].load() * chord.front().velocity / 100 : vel[s].load();
            int str[6];
            voiceGuitar(id, sel, get("position"), 12 * (get("baseoct") + 2), str);
            const double gap = get("strumms") * ppqPerMs / 5.0, ring = time + get("release") * 100.0 * ppqPerMs;
            lastGuitar = (id + 1) + 100 * sel;
            const double h = get("human") * ppqPerMs * random.nextDouble();   // one timing error for the whole step
            guitarStep(random, gtr[s].load(), str, time, ring, gv, gap, [&](int note, int velocity, double on, double end)
            { emit(note, 1, velocity, on, end, h); });
        }
        if (!audible(P_ARP)) return;
        emitPart = P_ARP;
        work = chord;
        if (slot >= 0)   // a slot key plays its chord on the arpeggiator too
        {
            int tones[4]; const int count = chordTones(id, tones);
            work.clear();
            for (int k = 0; k < count; ++k) work.push_back({ 48 + id / 6 + tones[k], chord.front().channel, chord.front().velocity, k });
        }
        const int mode = get("arpmode");
        auto byOrder = [](const Note& x, const Note& y) { return x.order < y.order; };
        if (mode == 4) std::sort(work.begin(), work.end(), byOrder);
        const int n = (int) work.size(), ch = partChannel[P_ARP];
        const int v = get("sens") ? vel[s].load() * work[0].velocity / 100 : vel[s].load();
        const double off = time + stepLen * get("gate") / 100.0;
        int lowest = 127;
        for (auto& x : work) lowest = jmin(lowest, x.number);
        for (auto& x : work) x.number = jlimit(0, 127, x.number + 12 * (get("baseoct") + 2 - lowest / 12));
        const uint64 starts = aon[s].load() & ~atie[s].load() & ~amute[s].load();
        if (starts == 0) return;
        const int total = n * get("octaves");
        int idx = counter % total;
        if (mode == 1) idx = total - 1 - idx;
        if (mode == 2 && total > 1) { idx = counter % (2 * total - 2); if (idx >= total) idx = 2 * total - 2 - idx; }
        if (mode == 3) idx = random.nextInt(total);
        ++counter;
        const double strum = get("strum") / 100.0 * len * 0.15;
        ccChannel = ch;
        if (const int pn = pan[s].load(); pn != lastPan && !pSynth[P_ARP]) { send(out, P_ARP, MidiMessage::controllerEvent(ch, 10, pn), i); lastPan = pn; }
        if (const bool glide = slide[s].load() != 0; glide != porta)
        {
            if (glide) send(out, P_ARP, MidiMessage::controllerEvent(ch, 5, 50), i);   // portamento time
            send(out, P_ARP, MidiMessage::controllerEvent(ch, 65, glide ? 127 : 0), i); porta = glide;
        }
        int played = 0;
        for (int r = 0; r < 49; ++r)
        {
            if (!(starts & bit(r))) continue;
            int k = 0;   // long note: count tied cells
            while (s + k + 1 < seqLength() && (atie[s + k + 1].load() & aon[s + k + 1].load() & bit(r))) ++k;
            double end = off + k * len;   // a slide on the next step: overlap the notes (legato)
            if (slide[(s + k + 1) % seqLength()].load()) end = time + stepLen + k * len + (get("human") + 30) * ppqPerMs;
            const int first = mode == 5 ? 0 : idx, last = mode == 5 ? total : idx + 1;
            for (int i = first; i < last; ++i)
            {
                const Note& h = work[(size_t) (i % n)];
                const int note = h.number + 12 * (i / n) + r - 24;
                if (note >= 0 && note < 128) emit(note, h.channel, v, time + strum * played++, end);
            }
        }
    }
};

static int gTheme = 2, gAccent = 5, gLang = 0;   // only Minimal remains; gAccent: green, purple, blue, rosewood, night, stage (default)
static const uint32 accents[] = { 0xff8ee6a8, 0xffb794ff, 0xff6cb6ff, 0xffff8a7a, 0xff4fd6d0, 0xff93e04c };   // theme: 0 Neon, 1 Metric ; language: 0 English, 1 Persian
static Colour themeBase(uint32 c)
{
    if (gTheme == 2) return Colour(c);
    if (gTheme == 0) return Colour(c);
    static const uint32 map[][2] = { {0xff060b14,0xff2b2c2e},{0xff172836,0xff404144},{0xff0a121c,0xff232426},{0xff2fc99a,0xff94a7b8},
        {0xffd8fff1,0xffc9d3dc},{0xff3ee6b0,0xff9db2c4},{0xffeef6ff,0xffe4e4e2},{0xff7d93a6,0xffa2a3a5},{0xff0a121b,0xff29292c},
        {0xff33495a,0xff6e6f73},{0xff243b4d,0xff5c5d61},{0xff122130,0xff3d3e42},{0xff264052,0xff4f5054},{0xff1a2b39,0xff343538},
        {0xff2c4456,0xff202123},{0xff0e1a25,0xff2e2f31},{0xff1a2e3c,0xff4d4e52},{0xff111f2c,0xff38393c},{0xff2a4152,0xff626367},{0xff6a7078,0xff747578} };
    for (auto& m : map) if (m[0] == c) return Colour(m[1]);
    return Colour(c);
}
static Colour th(uint32 c)
{
    const auto col = themeBase(c);
    if (gTheme == 2)   // Minimal: neutral near-black with one mint accent
    {
        if (col.getBrightness() > 0.55f && col.getSaturation() > 0.45f) return Colour(accents[gAccent]);
        const float v = col.getBrightness();
        const bool dark = v < 0.45f, wood = gAccent == 3;   // rosewood: warm brown surfaces, cream text
        if (gAccent == 5)   // stage: graphite hardware, green LEDs
            return Colour::fromHSV(0.6f, dark ? 0.07f : 0.04f, dark ? v * 0.3f : v * 0.92f, col.getFloatAlpha());
        if (gAccent == 4)   // night: much darker surfaces, turquoise accent
            return Colour::fromHSV(0.5f, dark ? 0.18f : 0.05f, dark ? v * 0.42f : v * 0.92f, col.getFloatAlpha());
        return Colour::fromHSV(wood ? (dark ? 0.985f : 0.09f) : 0.6f, wood ? (dark ? 0.26f : 0.11f) : 0.12f,
                               dark ? v * 0.62f + 0.02f : v * 0.9f, col.getFloatAlpha());
    }
    if (gTheme == 0) return col.darker(0.15f);
    return col.getBrightness() < 0.5f ? col.darker(0.25f) : col;
}
static Colour bg, panel, line, accent, light, noteCol, text, dim;
// one colour per part: ARP, GUITAR, DRUM, CHORD, BASS, LOOP
static const uint32 partHue[] = { 0xff93e04c, 0xffffa53d, 0xffff5f63, 0xffb58cff, 0xff4fa8ff, 0xff38d6cc };
static void tint(Component& c, uint32 colour) { c.getProperties().set("led", (int64) colour); }
static void applyTheme()
{
    bg = th(0xff060b14); panel = th(0xff172836); line = th(0xff0a121c); accent = th(0xff2fc99a);
    light = th(0xffd8fff1); noteCol = th(0xff3ee6b0); text = th(0xffeef6ff); dim = th(0xff7d93a6);
}
static String tr(const char* en)
{
    if (gLang == 0) return en;
    static const char* t[][2] = { {"SECTION","بخش"},{"METER","میزان"},{"HOLD START","شروع"},{"QUANTIZE","کوانتایز"},{"MODE","حالت"},{"FILTER","فیلتر"},
        {"LENGTH","طول"},{"OCTAVE","اکتاو"},{"GATE","گیت"},{"STRUM","استرام"},{"SHUFFLE","شافل"},{"STRUM MS","زمان استرام"},{"HUM TIME","خطای زمان"},
        {"SEPARATION","فاصله سیم"},{"HUM VEL","خطای شدت"},{"RELEASE","رهش"},{"POSITION","پوزیشن"},{"RANGE","دامنه"},{"HOLD","نگه‌داشتن"},{"CLEAR","پاک کردن"},
        {"1 BAR","یک میزان"},{"EXPORT MIDI","خروجی میدی"},{"IMPORT MIDI","ورود میدی"},{"LOAD PRESET","باز کردن"},{"SAVE PRESET","ذخیره"},
        {"VEL SENS","حساسیت"},{"INSTRUMENT","ساز"},{"OPEN","نمایش"},{"SCAN","اسکن"},{"SETTINGS","تنظیمات"},{"Theme","تم"},{"Language","زبان"},
        {"About","درباره"},{"Software Developer:","برنامه‌نویس:"},{"Support Contact Number:","شماره پشتیبانی:"},{"Instagram","اینستاگرام"},{"Remove row","حذف ردیف"},{"+ Add row","+ افزودن ردیف"},{"Green","سبز"},{"Purple","بنفش"},{"Blue","آبی"},{"Rosewood","چوب رز"},{"Night","شب"},{"Stage","استیج"},{"Draw","قلم"},{"Paint","پینت"},{"Select","انتخاب"},{"Mute","میوت"},{"Erase","پاک‌کن"},{"Lock","قفل"},{"Fit","اندازه"},{"Patterns","پترن‌ها"},{"MAIN","اصلی"},{"GROOVE","گرووْ"},{"ARP","آرپ"},{"GUITAR","گیتار"},{"New","جدید"},{"Duplicate","تکثیر"},{"Delete","حذف"} };
    for (auto& p : t) if (String(p[0]) == en) return String::fromUTF8(p[1]);
    return en;
}

static Font uiFont(float height, bool bold = false)   // embedded Plus Jakarta Sans, Vazirmatn for Persian
{
    #define SAHRA_FACE(n) Typeface::createSystemTypefaceFor(BinaryData::n##_ttf, BinaryData::n##_ttfSize)
    static const Typeface::Ptr faces[] = { SAHRA_FACE(regular), SAHRA_FACE(bold), SAHRA_FACE(fa), SAHRA_FACE(fabold) };
    #undef SAHRA_FACE
    return Font(FontOptions(faces[(gLang == 1 ? 2 : 0) + (bold ? 1 : 0)]).withHeight(height * 1.06f));
}

static Font displayFont(float height)   // Unbounded: brand name and big labels
{
    static const Typeface::Ptr face = Typeface::createSystemTypefaceFor(BinaryData::display_ttf, BinaryData::display_ttfSize);
    return Font(FontOptions(face).withHeight(height));
}

static void brushed(Graphics& g, Rectangle<float> area, float alpha)   // brushed-metal grain
{
    if (gTheme == 2) return;
    static const Image grain = []
    {
        Image im(Image::ARGB, 512, 512, true); Random r(7);
        for (int y = 0; y < 512; ++y)
        {
            float v = r.nextFloat();
            for (int x = 0; x < 512; ++x)
            {
                v = jlimit(0.0f, 1.0f, v + (r.nextFloat() - 0.5f) * 0.18f);
                im.setPixelAt(x, y, (v > 0.5f ? Colours::white : Colours::black).withAlpha(std::abs(v - 0.5f)));
            }
        }
        return im;
    }();
    Graphics::ScopedSaveState keep(g);
    g.reduceClipRegion(area.toNearestInt()); g.setOpacity(alpha);
    for (float y = area.getY(); y < area.getBottom(); y += 512)
        for (float x = area.getX(); x < area.getRight(); x += 512) g.drawImageAt(grain, (int) x, (int) y);
}
static void screw(Graphics& g, float x, float y)
{
    if (gTheme == 2) return;
    g.setColour(Colours::black.withAlpha(0.6f)); g.fillEllipse(x - 4.5f, y - 3.5f, 9.0f, 9.0f);
    g.setGradientFill(ColourGradient(Colour(0xffa6a7aa), x - 3, y - 3, Colour(0xff2c2d30), x + 3, y + 3, false));
    g.fillEllipse(x - 4, y - 4, 8.0f, 8.0f);
    g.setColour(Colour(0xff151517)); g.drawLine(x - 2.2f, y + 1.4f, x + 2.2f, y - 1.4f, 1.3f);
}
static void woodCheek(Graphics& g, Rectangle<float> r)
{
    if (gTheme == 2) return;
    g.setGradientFill(ColourGradient(Colour(0xff5a3420), r.getX(), 0, Colour(0xff24130b), r.getRight(), 0, false));
    g.fillRect(r);
    Random rnd(3);
    for (int i = 0; i < 60; ++i)
    {
        g.setColour((i % 3 ? Colours::black : Colour(0xffb97a4a)).withAlpha(0.22f));
        g.fillRect(r.getX() + rnd.nextFloat() * r.getWidth(), rnd.nextFloat() * r.getHeight(), 1.0f, 30.0f + rnd.nextFloat() * 160.0f);
    }
}

struct Metal : LookAndFeel_V4
{
    Font getComboBoxFont(ComboBox&) override { return uiFont(15.0f, true); }
    Font getPopupMenuFont() override { return uiFont(15.0f); }
    Font getTextButtonFont(TextButton&, int) override { return uiFont(14.0f, true); }
    void drawButtonText(Graphics& g, TextButton& b, bool, bool) override
    {
        const bool two = b.getButtonText().containsChar('\n');
        g.setFont(uiFont(two ? 12.0f : 14.0f, true));
        g.setColour(b.findColour(b.getToggleState() ? TextButton::textColourOnId : TextButton::textColourOffId).withMultipliedAlpha(b.isEnabled() ? 1.0f : 0.4f));
        g.drawFittedText(b.getButtonText(), b.getLocalBounds().reduced(3, 0), Justification::centred, two ? 2 : 1);
    }
    void drawRotarySlider(Graphics& g, int x, int y, int w, int h, float pos, float a0, float a1, Slider& sl) override
    {
        const float r = jmin(w, h) * 0.5f - 3, cx = x + w * 0.5f, cy = y + h * 0.5f - 1, a = a0 + pos * (a1 - a0);
        const bool m = gTheme == 1, off = !sl.isEnabled();
        if (off) g.beginTransparencyLayer(0.3f);
        if (gTheme == 2)
        {
            Path track, arc;
            const float rr = r - 3;
            track.addCentredArc(cx, cy, rr, rr, 0.0f, a0, a1, true); arc.addCentredArc(cx, cy, rr, rr, 0.0f, a0, a, true);
            g.setColour(Colours::white.withAlpha(0.1f)); g.strokePath(track, PathStrokeType(3.0f));
            g.setColour(sl.getProperties().contains("led") ? Colour((uint32) (int64) sl.getProperties()["led"]) : noteCol); g.strokePath(arc, PathStrokeType(3.0f));
            g.setColour(Colours::white); g.setFont(uiFont(rr * 0.55f, true));
            g.drawText((sl.getProperties().contains("note") ? "C" : "") + String(roundToInt(sl.getValue())), x, (int) (cy - rr), w, (int) (2 * rr), Justification::centred);
            if (off) g.endTransparencyLayer();
            return;
        }
        auto disc = [&](float rad, float dy) { return Rectangle<float>(cx - rad, cy - rad + dy, 2 * rad, 2 * rad); };
        auto ball = [&](Rectangle<float> e, Colour hi, Colour lo)   // lit from the upper left
        {
            g.setGradientFill(ColourGradient(hi, e.getX() + e.getWidth() * 0.32f, e.getY() + e.getHeight() * 0.25f,
                                             lo, e.getRight(), e.getBottom(), true));
            g.fillEllipse(e);
        };
        // value track
        Path track, arc;
        track.addCentredArc(cx, cy, r, r, 0.0f, a0, a1, true); arc.addCentredArc(cx, cy, r, r, 0.0f, a0, a, true);
        const PathStrokeType stroke(3.0f, PathStrokeType::curved, PathStrokeType::rounded);
        g.setColour(Colours::black.withAlpha(0.55f)); g.strokePath(track, stroke);
        g.setColour(accent); g.strokePath(arc, stroke);
        // drop shadow, side wall, bevel, cap
        const float body = r - 4.5f;
        for (int i = 4; i > 0; --i) { g.setColour(Colours::black.withAlpha(0.13f)); g.fillEllipse(disc(body + i * 0.6f, 2.0f + i * 0.8f)); }
        g.setGradientFill(ColourGradient(Colour(m ? 0xff77787c : 0xff3b5870), cx, cy - body, Colour(m ? 0xff1c1d1f : 0xff050b12), cx, cy + body, false));
        g.fillEllipse(disc(body, 0));
        ball(disc(body * 0.86f, -1.0f), Colour(m ? 0xffa4a5a9 : 0xff486a84), Colour(m ? 0xff35363a : 0xff0b1621));
        const auto cap = disc(body * 0.68f, -1.0f);
        g.setGradientFill(ColourGradient(Colour(m ? 0xff3c3d41 : 0xff132333), cx, cap.getY(), Colour(m ? 0xff5e5f63 : 0xff233c50), cx, cap.getBottom(), false));
        g.fillEllipse(cap);
        g.setColour(Colours::white.withAlpha(0.16f)); g.drawEllipse(disc(body * 0.86f, -1.0f), 0.8f);
        // pointer
        g.setColour(light);
        g.drawLine(cx + std::sin(a) * body * 0.68f, cy - 1 - std::cos(a) * body * 0.68f,
                   cx + std::sin(a) * body * 0.93f, cy - 1 - std::cos(a) * body * 0.93f, 3.0f);
        g.setColour(Colours::white); g.setFont(uiFont(body * 0.52f, true));
        g.drawText((sl.getProperties().contains("note") ? "C" : "") + String(roundToInt(sl.getValue())), cap.expanded(4.0f, 0), Justification::centred);
        if (off) g.endTransparencyLayer();
    }
    void drawButtonBackground(Graphics& g, Button& b, const Colour&, bool over, bool down) override
    {
        auto r = b.getLocalBounds().toFloat().reduced(1.5f);
        if (gAccent == 5)   // stage: raised hardware key with a light strip
        {
            const bool lit = b.getToggleState(), in = lit || down;
            g.setColour(Colours::black.withAlpha(0.7f)); g.fillRoundedRectangle(r.translated(0, 1.2f), 4.0f);
            const Colour face(over ? 0xff2b2f36 : 0xff1e2127);
            g.setGradientFill(ColourGradient(in ? face.darker(0.5f) : face.brighter(0.12f), 0, r.getY(), in ? face.darker(0.2f) : face.darker(0.45f), 0, r.getBottom(), false));
            g.fillRoundedRectangle(r.reduced(0, 0.5f), 4.0f);
            g.setColour(Colours::white.withAlpha(0.09f)); g.drawRoundedRectangle(r.reduced(0.5f, 1.0f), 4.0f, 1.0f);
            const Colour led = b.getProperties().contains("led") ? Colour((uint32) (int64) b.getProperties()["led"]) : noteCol;
            const float lw = jlimit(8.0f, 34.0f, r.getWidth() * 0.34f), lx = r.getCentreX() - lw * 0.5f;
            if (lit) { g.setColour(led.withAlpha(0.28f)); g.fillRoundedRectangle(lx - 3, r.getY() + 1.0f, lw + 6, 6.0f, 3.0f); }
            g.setColour(lit ? led : led.withAlpha(0.38f));
            g.fillRoundedRectangle(lx, r.getY() + 2.8f, lw, 2.4f, 1.2f);
            return;
        }
        if (gTheme == 2)
        {
            const bool sel = b.getToggleState() || down;
            g.setColour(sel ? noteCol.withAlpha(0.22f) : over ? Colours::white.withAlpha(0.09f) : Colours::white.withAlpha(0.04f));
            g.fillRoundedRectangle(r, 5.0f);
            return;
        }
        const bool on = b.getToggleState(), in = on || down;
        g.setColour(Colours::black.withAlpha(0.55f)); g.fillRoundedRectangle(r.translated(0, in ? 0.5f : 1.8f), 4.0f);
        const auto base = th(over ? 0xff264052 : 0xff1a2b39);
        g.setGradientFill(ColourGradient(in ? base.darker(0.45f) : base.brighter(0.2f), 0, r.getY(),
                                         in ? base.darker(0.15f) : base.darker(0.25f), 0, r.getBottom(), false));
        g.fillRoundedRectangle(r, 4.0f);
        g.setColour(Colours::white.withAlpha(in ? 0.05f : 0.16f));
        g.fillRect(r.getX() + 3, r.getY() + 1, r.getWidth() - 6, 1.0f);
        g.setColour(Colour(0xff0b0c0d)); g.drawRoundedRectangle(r, 4.0f, 1.0f);
        if (on)   // amber LED
        {
            const float cx = r.getCentreX();
            g.setColour(Colour(0x55ff9a2e)); g.fillRoundedRectangle(cx - 10, r.getBottom() - 6.5f, 20, 6, 3);
            g.setColour(noteCol); g.fillRoundedRectangle(cx - 7, r.getBottom() - 5, 14, 3, 1.5f);
        }
    }
};

// segmented selector bound to a choice parameter
struct Segments : Component
{
    OwnedArray<TextButton> buttons;
    std::unique_ptr<ParameterAttachment> attach;
    std::function<void()> onUser;
    TextButton pick;
    bool drop = false;
    StringArray list;
    int current = 0;
    void choose(int i) { attach->setValueAsCompleteGesture((float) i); if (onUser) onUser(); }
    void show()
    {
        PopupMenu menu;
        menu.setLookAndFeel(&getLookAndFeel());
        for (int i = 0; i < list.size(); ++i) menu.addItem(i + 1, buttons[i]->getButtonText(), true, i == current);
        menu.showMenuAsync(PopupMenu::Options().withTargetComponent(pick),
            [safe = Component::SafePointer<Segments>(this)](int id) { if (safe != nullptr && id > 0) safe->choose(id - 1); });
    }
    void refreshPick() { if (drop && current < buttons.size()) pick.setButtonText(buttons[current]->getButtonText() + String::fromUTF8("  \xe2\x96\xbe")); }
    void init(RangedAudioParameter& p, const StringArray& items)
    {
        list = items;
        if (drop) { addAndMakeVisible(pick); pick.onClick = [this] { show(); }; }
        for (int i = 0; i < items.size(); ++i)
        {
            auto* b = buttons.add(new TextButton(items[i]));
            if (drop) addChildComponent(b); else addAndMakeVisible(b);
            b->onClick = [this, i] { choose(i); };
        }
        attach = std::make_unique<ParameterAttachment>(p, [this](float v)
        { current = roundToInt(v); for (int i = 0; i < buttons.size(); ++i) buttons[i]->setToggleState(i == current, dontSendNotification); refreshPick(); });
        attach->sendInitialUpdate();
    }
    void paint(Graphics& g) override { g.setColour(th(0xff0e1a25)); g.fillRoundedRectangle(getLocalBounds().toFloat(), 6); }
    void resized() override
    {
        auto r = getLocalBounds().reduced(2);
        if (drop) { pick.setBounds(r); refreshPick(); return; }
        for (int i = 0; i < buttons.size(); ++i)
            buttons[i]->setBounds(r.removeFromLeft(r.getWidth() / (buttons.size() - i)));
    }
};

struct Roll : Component, Timer
{
    Arp& a; bool paintOn = true; int startStep = 0, startRow = 0;
    bool guitar() const { return a.get("section") == 1; }
    int rows() const { return drums() ? a.drumRows.load() : guitar() ? 14 : ROWS; }
    uint64 cell(int s) const { return drums() ? a.drum[s].load() : (uint64) (uint32) (guitar() ? a.gtr : a.mask)[s].load(); }
    void setCell(int s, uint64 v) { if (drums()) a.drum[s] = v; else (guitar() ? a.gtr : a.mask)[s] = (int) v; }
    static String noteName(int n) { return MidiMessage::getMidiNoteName(n, true, true, 3); }
    int scroll = 0;   // first visible drum row
    int visibleRows() const { return jmax(1, (getHeight() - TOP - VEL) / minRow); }
    static constexpr int minRow = 18;
    int maxScroll() const { return drums() ? jmax(0, rows() - visibleRows()) : 0; }
    float yOf(int r) const { return TOP + (drums() ? r - scroll : rows() - 1 - r) * ch(); }   // drum rows run top-down
    bool rowShown(int r) const { return !drums() || (r >= scroll && r < scroll + visibleRows()); }
    Rectangle<int> addButton() const { return { 10, 1, 88, TOP - 3 }; }

    void noteMenu(int row)   // row < 0 adds a new row
    {
        PopupMenu m;
        m.setLookAndFeel(&getLookAndFeel());
        const int current = row < 0 ? -1 : a.drumNote[row].load();
        for (int base = 0; base < 128; base += 12)
        {
            PopupMenu sub;
            for (int n = base; n < jmin(128, base + 12); ++n)
            {
                bool used = false;
                for (int r = 0; r < a.drumRows.load(); ++r) used = used || a.drumNote[r].load() == n;
                sub.addItem(n + 1, noteName(n), !used, n == current);
            }
            m.addSubMenu(noteName(base) + " - " + noteName(jmin(127, base + 11)), sub, true, nullptr,
                         current >= base && current < base + 12);
        }
        if (row >= 0) { m.addSeparator(); m.addItem(1000, tr("Remove row"), a.drumRows.load() > 1); }
        m.showMenuAsync(PopupMenu::Options(), [safe = Component::SafePointer<Roll>(this), row](int id)
        {
            if (safe == nullptr || id == 0) return;
            auto& p = safe->a;
            if (id == 1000) { p.removeDrumRow(row); safe->sel = jlimit(0, p.drumRows.load() - 1, safe->sel); }
            else if (row >= 0) p.drumNote[row] = id - 1;
            else { const int r = p.addDrumRow(id - 1); if (r >= 0) { safe->sel = r; safe->scroll = DRUMS; } }
            safe->repaint();
        });
    }
    void addNextRow()   // the + button: one note above the last row
    {
        auto used = [this](int n) { for (int r = 0; r < a.drumRows.load(); ++r) if (a.drumNote[r].load() == n) return true; return false; };
        int n = (a.drumNote[a.drumRows.load() - 1].load() + 1) % 128;
        for (int i = 0; i < 128 && used(n); ++i) n = (n + 1) % 128;
        const int r = a.addDrumRow(n);
        if (r >= 0) { sel = r; scroll = DRUMS; }
        repaint();
    }
    void mouseWheelMove(const MouseEvent& e, const MouseWheelDetails& d) override
    {
        if (!drums() || d.deltaY == 0) return Component::mouseWheelMove(e, d);
        scroll = jlimit(0, maxScroll(), scroll + (d.deltaY < 0 ? 1 : -1));
        repaint();
    }
    String name(int r) const
    {
        if (drums()) return noteName(a.drumNote[r].load());
        if (guitar()) return StringArray{"String 6","String 5","String 4","String 3","String 2","String 1","Up","Down","Mute","Dn Bass","Dn Treble","Up Treble","Up Bass","Up Mute"}[r];
        return String(StringArray{"C","C#","D","D#","E","F","F#","G","G#","A","A#","B"}[r % 12]) + String(3 + r / 12);
    }
    static constexpr int TOP = 22, VEL = 80;
    int sel = 0, ln = 0;
    static constexpr int TAB = 20;
    bool drums() const { return a.get("section") == 2; }
    int left() const { return drums() ? 130 : 62; }
    int velAt(int s) const { return drums() ? a.dvel[sel][s].load() : a.vel[s].load(); }
    Roll(Arp& p) : a(p) { startTimerHz(30); }
    void timerCallback() override { repaint(); }
    float cw() const { return (getWidth() - left()) / (float) a.get("length"); }
    double baseLen() const { return speedLen[a.get("speed")]; }
    double timeOf(int k) const { return a.stepStart(k, baseLen(), 0.0) - (k == a.get("length") ? 0.0 : 0.0); }
    float xOf(int k) const
    {
        const int n = a.get("length");
        return left() + (float) ((getWidth() - left()) * (timeOf(k) - (a.gCount > 0 ? 0.0 : timeOf(0))) / jmax(0.001, timeOf(n)));
    }
    float wOf(int k) const { return xOf(k + 1) - xOf(k); }
    float ch() const { return (getHeight() - TOP - VEL) / (float) (drums() ? jlimit(1, visibleRows(), jmax(8, rows())) : rows()); }

    void paint(Graphics& g) override
    {
        g.fillAll(bg);
        scroll = jlimit(0, maxScroll(), scroll); sel = jlimit(0, jmax(0, a.drumRows.load() - 1), sel);
        const int length = a.get("length"), m = a.get("meter"), now = a.playStep.load();
        const double len = speedLen[a.get("speed")], beat = 4.0 / meterDen[m], bar = beat * meterNum[m];
        auto onLine = [](double t, double unit) { return std::abs(t / unit - std::round(t / unit)) < 0.001; };
        for (int r = 0; r < rows(); ++r)
        {
            if (!rowShown(r)) continue;
            const float y = yOf(r);
            const bool black = !drums() && !guitar() && String("010100101010")[r % 12] == '1';
            g.setColour(black ? panel.darker(0.5f) : panel);
            g.fillRect((float) left(), y, (float) (getWidth() - left()), ch() - 1);
            g.setColour(text); g.setFont(uiFont(11.0f));
            g.drawText(name(r) + (drums() ? String::fromUTF8(" \xe2\x96\xbe") : String()), 0, (int) y, (drums() ? 70 : left()) - 6, (int) ch(), Justification::centredRight);
            if (drums())
            {
                g.setColour(Colour::fromHSV(std::fmod(0.5f + r * 0.085f, 1.0f), 0.85f, 0.9f, 1.0f));
                g.fillRect(2.0f, y + 1, 5.0f, ch() - 2);
                for (int k = 0; k < 2; ++k)
                {
                    const bool on = ((k ? a.dsolo : a.dmute).load() >> r) & 1;
                    g.setColour(on ? (k ? Colour(0xffd9534f) : Colour(0xffe0b040)) : panel.brighter(0.15f));
                    g.fillRoundedRectangle(74.0f + k * 26, y + 1, 22.0f, ch() - 2, 3.0f);
                    g.setColour(text); g.drawText(k ? "S" : "M", 74 + k * 26, (int) y, 22, (int) ch(), Justification::centred);
                }
                if (r == sel) { g.setColour(accent); g.drawRect(10.0f, y, 60.0f, ch(), 1.0f); }
            }
        }
        if (guitar()) { g.setColour(accent); g.fillRect(0.0f, TOP + 8 * ch() - 1, (float) getWidth(), 2.0f); }
        for (int s = 0; s < length; ++s)
        {
            const float x = xOf(s), cw_ = wOf(s);
            const double at = timeOf(s);
            const bool isBar = onLine(at, bar), isBeat = onLine(at, beat);
            if (s == now) { g.setColour((gTheme == 1 ? Colour(0xffe08a45) : accent).withAlpha(0.22f)); g.fillRect(x, (float) TOP, cw_, (float) (getHeight() - TOP)); }
            g.setColour(isBar ? accent : isBeat ? th(0xff6a7078) : line);
            g.fillRect(x, (float) TOP, isBar ? 2.0f : 1.0f, (float) (getHeight() - TOP));
            if (isBeat)
            {
                const int barNo = (int) std::floor(at / bar + 0.001) + 1;
                const int beatNo = (int) std::round((at - (barNo - 1) * bar) / beat) + 1;
                g.setColour(isBar ? accent.brighter(0.6f) : text.withAlpha(0.6f));
                g.setFont(uiFont(isBar ? 13.0f : 11.0f, isBar));
                g.drawText(String(barNo) + "." + String(beatNo), (int) x + 4, 0, 36, TOP, Justification::centredLeft);
            }
            if (drums())
                for (int r = 0; r < rows(); ++r)
                {
                    if (!rowShown(r)) continue;
                    g.setColour(panel.brighter((int) std::floor(at / beat + 0.001) % 2 == 0 ? 0.3f : 0.05f));
                    g.fillRoundedRectangle(x + 2, yOf(r) + 1, cw_ - 4, ch() - 3, 2.0f);
                }
            for (int r = 0; r < rows(); ++r)
                if (rowShown(r) && (cell(s) & Arp::bit(r)))
                {
                    const bool tied = !drums() && !guitar() && s > 0 && (a.tie[s].load() & (1 << r));
                    g.setColour(noteCol.withAlpha(0.45f + 0.55f * (drums() ? a.dvel[r][s].load() : a.vel[s].load()) / 127.0f));
                    g.fillRoundedRectangle(x + (tied ? -3 : 2), yOf(r) + 1, cw_ - (tied ? -1 : 4), ch() - 3, 2.0f);
                }
            const int full = drums() ? VEL - TAB - 4 : VEL - 8;
            const float h = drums() ? full * a.lane(ln, sel, s).load() / (float) laneHi[ln] : full * velAt(s) / 127.0f;
            if (gTheme == 1) { g.setColour(Colour(0xff48494c)); g.fillRect(x + 3, (float) (getHeight() - full), drums() ? cw_ - 6 : jmin(6.0f, cw_ - 4), (float) full); }
            g.setColour(accent);
            g.fillRect(x + 3, getHeight() - h, drums() ? cw_ - 6 : jmin(6.0f, cw_ - 4), h);
        }
    }
    void paintOverChildren(Graphics& g) override
    {
        if (!drums()) return;
        g.setColour(panel.brighter(0.2f)); g.fillRoundedRectangle(addButton().toFloat(), 4.0f);
        g.setColour(text); g.setFont(uiFont(12.0f, true)); g.drawText(tr("+ Add row"), addButton(), Justification::centred);
        const char* n[] = { "Velocity", "Repeats", "Probability", "Offset", "Gate" };
        for (int i = 0; i < 5; ++i)
        {
            const Rectangle<int> t(left() + i * 92, getHeight() - VEL, 90, TAB - 2);
            g.setColour(i == ln ? accent : panel); g.fillRoundedRectangle(t.toFloat(), 3.0f);
            g.setColour(i == ln ? bg : text); g.setFont(uiFont(12.0f, true)); g.drawText(n[i], t, Justification::centred);
        }
        g.setColour(dim); g.drawText(name(sel) + "  " + String(laneLo[ln]) + " - " + String(laneHi[ln]), 0, getHeight() - VEL + TAB, left() - 8, 20, Justification::centredRight);
    }
    int stepAt(const MouseEvent& e) const { int k = 0; while (k + 1 < a.get("length") && xOf(k + 1) <= e.x) ++k; return k; }
    int rowAt(const MouseEvent& e) const
    {
        const int i = (int) std::floor((e.y - TOP) / ch());
        return jlimit(0, rows() - 1, drums() ? scroll + i : rows() - 1 - i);
    }
    bool belowRows(const MouseEvent& e) const { return drums() && e.getMouseDownY() >= yOf(rows() - 1) + ch(); }
    bool inVel(const MouseEvent& e) const { return e.getMouseDownY() >= getHeight() - VEL; }
    void edit(const MouseEvent& e)
    {
        if (e.x < left()) return;
        const int s = stepAt(e);
        if (inVel(e))
        {
            if (!drums()) a.vel[s] = jlimit(1, 127, (getHeight() - e.y) * 127 / (VEL - 8));
            else if (e.getMouseDownY() >= getHeight() - VEL + TAB)
                a.lane(ln, sel, s) = jlimit(laneLo[ln], laneHi[ln], roundToInt((getHeight() - e.y) * laneHi[ln] / (float) (VEL - TAB - 4)));
        }
        else if (e.y >= TOP && e.y < getHeight() - VEL && !belowRows(e))
        {
            const uint64 bit = Arp::bit(startRow);
            for (int k = jmin(s, startStep); k <= jmax(s, startStep); ++k)   // drag sideways = long note
            {
                setCell(k, paintOn ? (cell(k) | bit) : (cell(k) & ~bit));
                if (!drums() && !guitar()) a.tie[k] = paintOn && k > startStep ? (a.tie[k].load() | (int) bit) : (a.tie[k].load() & ~(int) bit);
            }
        }
        repaint();
    }
    void mouseDown(const MouseEvent& e) override
    {
        if (drums() && addButton().contains(e.getPosition())) { e.mods.isPopupMenu() ? noteMenu(-1) : addNextRow(); return; }
        if (belowRows(e) && !inVel(e)) return;
        if (drums() && inVel(e) && e.y < getHeight() - VEL + TAB)
        {
            const int i = (e.x - left()) / 92;
            if (e.x >= left() && i < 5) ln = i;
            repaint(); return;
        }
        if (drums() && e.x < left() && e.y >= TOP && !inVel(e))
        {
            sel = rowAt(e);
            if (e.x < 74) noteMenu(sel);
            else if (e.x < 100) a.dmute ^= Arp::bit(sel);
            else a.dsolo ^= Arp::bit(sel);
            return;
        }
        if (e.x >= left() && e.y >= TOP && !inVel(e))
        {
            startStep = stepAt(e); startRow = rowAt(e);
            sel = drums() ? startRow : 0;
            paintOn = !(cell(startStep) & Arp::bit(startRow));
        }
        edit(e);
    }
    void mouseDrag(const MouseEvent& e) override { edit(e); }
};

// drum pattern slots with new / duplicate / delete
struct PatternBar : Component
{
    Arp& a; bool vertical = true;
    TextButton slot[Arp::MAXPAT], add, dup, del;
    std::function<void()> onUse;
    PatternBar(Arp& p) : a(p)
    {
        for (int i = 0; i < Arp::MAXPAT; ++i)
        {
            slot[i].setButtonText(String(i + 1)); addChildComponent(slot[i]);
            slot[i].onClick = [this, i] { a.selectPattern(i); used(); };
        }
        for (auto* b : { &add, &dup, &del }) addAndMakeVisible(b);
        add.onClick = [this] { a.addPattern(false); used(); };
        dup.onClick = [this] { a.addPattern(true); used(); };
        del.onClick = [this] { a.deletePattern(); used(); };
    }
    void used() { if (onUse) onUse(); refresh(); }
    void refresh()
    {
        const int n = (int) a.patterns.size();
        add.setButtonText(vertical ? "+ " + tr("New") : String("+")); dup.setButtonText(tr("Duplicate")); del.setButtonText(tr("Delete"));
        add.setEnabled(n < Arp::MAXPAT); dup.setEnabled(n < Arp::MAXPAT); del.setEnabled(n > 1);
        for (int i = 0; i < Arp::MAXPAT; ++i) { slot[i].setVisible(i < n); slot[i].setToggleState(i == a.curPattern.load(), dontSendNotification); }
    }
    void paint(Graphics& g) override
    {
        if (!vertical) return;
        g.setColour(text); g.setFont(uiFont(15.0f, true));
        g.drawText(tr("Patterns"), 0, 0, getWidth(), 22, Justification::centred);
    }
    void resized() override
    {
        auto r = getLocalBounds();
        if (vertical)
        {
            r.removeFromTop(26);
            const int w = r.getWidth() / 4;
            for (int i = 0; i < Arp::MAXPAT; ++i) slot[i].setBounds(r.getX() + i % 4 * w, r.getY() + i / 4 * 34, w, 32);
            r.removeFromTop(142);
            auto row = r.removeFromTop(30); add.setBounds(row);
            r.removeFromTop(4); row = r.removeFromTop(30);
            dup.setBounds(row.removeFromLeft(row.getWidth() * 3 / 5)); del.setBounds(row);
        }
        else
        {
            del.setBounds(r.removeFromRight(62)); dup.setBounds(r.removeFromRight(80)); add.setBounds(r.removeFromRight(32));
            const int w = jmin(30, r.getWidth() / Arp::MAXPAT);
            for (int i = 0; i < Arp::MAXPAT; ++i) slot[i].setBounds(r.removeFromLeft(w));
        }
        refresh();
    }
};

#include "ArpView.h"
#include "BandViews.h"
#include "MixerPage.h"
#include "Arranger.h"
#include "Pages.h"

// transparent layer on top: animated RGB edges, glowing logo, level bars
struct Fx : Component, Timer
{
    std::function<void(Graphics&)> draw;
    Fx() { setInterceptsMouseClicks(false, false); startTimerHz(30); }
    void timerCallback() override { repaint(); }
    void paint(Graphics& g) override { if (draw) draw(g); }
};

static void rgbEdge(Graphics& g, Rectangle<float> r, float t, float shift)
{
    Path p; p.addRoundedRectangle(r, 14.0f);
    const float total = p.getLength();
    for (int c = 0; c < 4; ++c)   // four comets running round the card
    {
        const float head = std::fmod(t * 0.12f + c * 0.25f + shift, 1.0f);
        const Colour col = Colour::fromHSV(std::fmod(t * 0.07f + shift, 1.0f), 0.75f, 1.0f, 1.0f);
        Point<float> prev = p.getPointAlongPath(head * total);
        for (int i = 1; i <= 36; ++i)
        {
            const auto pt = p.getPointAlongPath(std::fmod(head - i * 0.004f + 1.0f, 1.0f) * total);
            const float fade = 1.0f - i / 37.0f;
            g.setColour(col.withAlpha(0.18f * fade)); g.drawLine({ prev, pt }, 8.0f);
            g.setColour(col.withAlpha(fade)); g.drawLine({ prev, pt }, 2.2f);
            prev = pt;
        }
    }
}

struct About : Component
{
    Image logo;
    HyperlinkButton insta { "@vahid_norouzi.music", URL("https://instagram.com/vahid_norouzi.music") };
    About() { addAndMakeVisible(insta); insta.setColour(HyperlinkButton::textColourId, Colour(0xfff5a9c8)); }
    void resized() override { insta.setFont(uiFont(15.0f, true), false); insta.setBounds(getWidth() / 2 + 20, 358, 190, 28); insta.setJustificationType(Justification::centredRight); }
    void mouseDown(const MouseEvent&) override { setVisible(false); }
    void paint(Graphics& g) override
    {
        g.fillAll(Colour(0xff2b2b2e));
        const int c = getWidth() / 2;
        g.drawImageWithin(logo, c - 50, 70, 100, 100, RectanglePlacement::centred);
        g.setColour(Colours::white); g.setFont(displayFont(22.0f)); g.drawText("SAHRA ARRANGER", c - 210, 182, 420, 30, Justification::centred);
        g.setColour(Colours::grey); g.setFont(uiFont(13.0f)); g.drawText("v" JucePlugin_VersionString, c - 210, 214, 420, 20, Justification::centred);
        const char* k[] = { "Software Developer:", "Support Contact Number:", "Instagram" };
        const char* v[] = { "Vahid Norouzi", "09194172466", "" };
        for (int i = 0; i < 3; ++i)
        {
            const int y = 260 + i * 49;
            g.setColour(Colours::grey); g.setFont(uiFont(15.0f)); g.drawText(tr(k[i]), c - 210, y, 240, 28, Justification::centredLeft);
            g.setColour(Colours::white); g.setFont(uiFont(15.0f, true)); g.drawText(v[i], c - 10, y, 220, 28, Justification::centredRight);
            g.setColour(Colour(0xff47474b)); g.fillRect(c - 210, y + 36, 420, 1);
        }
    }
};

struct Editor : AudioProcessorEditor, Timer, FileDragAndDropTarget
{
    Fx fx;
    About about;
    TextButton settings { "SETTINGS" };
    TextButton instBtn { "NO INSTRUMENT" }, openBtn { "OPEN" }, scanBtn { "SCAN" };
    std::unique_ptr<PluginDirectoryScanner> scanner;
    TextButton sens { "VEL SENS" }, midiIn { "IMPORT MIDI" }, bars[BARS];
    std::unique_ptr<AudioProcessorValueTreeState::ButtonAttachment> sensAt;
    int shownSection = -1;
    using State = AudioProcessorValueTreeState;
    Arp& a; Metal look; Roll roll; ArpView arpView { a }; ChordView chordView { a }; BassView bassView { a }; LoopView loopView { a }; Mixer mixer { a }; MixerPage page { a }; Arranger arranger { a }; SamplePage samplePage { a }; PresetPage presetPage { a }; Image logo, sign;
    PatternBar pats;
    Segments seg[3];
    ComboBox combo[3]; std::unique_ptr<State::ComboBoxAttachment> comboAt[3];   // [2] unused (was filter)
    Slider knob[12]; std::unique_ptr<State::SliderAttachment> knobAt[12];
    Label labels[18];
    TextButton hold { "HOLD" }, clear { "CLEAR" }, oneBar { "1 BAR" }, midiOut { "EXPORT MIDI" }, imp { "LOAD PRESET" }, exp { "SAVE PRESET" };
    std::unique_ptr<State::ButtonAttachment> holdAt;
    std::unique_ptr<FileChooser> chooser;

    Editor(Arp& p) : AudioProcessorEditor(p), a(p), roll(p), pats(p)
    {
        const auto cfg = StringArray::fromTokens(settingsFile().loadFileAsString(), false);
        gAccent = 5;
        if (cfg.size() > 1) { gAccent = jlimit(0, 5, cfg[0].getIntValue()); gLang = cfg[1].getIntValue(); }
        else   // first run after the update: keep the old language, start on the new default theme
        {
            auto oldFile = Arp::dataDir().getChildFile("settings-v23.txt");
            if (!oldFile.existsAsFile()) oldFile = Arp::dataDir().getChildFile("settings-v21.txt");
            if (!oldFile.existsAsFile()) oldFile = Arp::dataDir().getChildFile("settings-v18.txt");
            const auto old = StringArray::fromTokens(oldFile.loadFileAsString(), false);
            if (old.size() > 1) gLang = old[1].getIntValue();
        }
        applyTheme();
        look.setColour(ComboBox::backgroundColourId, th(0xff0e1a25));
        look.setColour(ComboBox::outlineColourId, line);
        look.setColour(ComboBox::textColourId, light);
        look.setColour(ComboBox::arrowColourId, accent);
        look.setColour(PopupMenu::backgroundColourId, panel);
        look.setColour(PopupMenu::highlightedBackgroundColourId, accent.darker(0.2f));
        look.setColour(Label::textColourId, dim);
        look.setColour(TextButton::textColourOffId, th(0xffb8b8b8));
        look.setColour(TextButton::textColourOnId, Colours::white);
        setLookAndFeel(&look);

        const char* sid[] = { "section", "meter", "start" };
        const StringArray* slist[] = { &sections, &meters, &starts };
        for (int i = 0; i < 3; ++i)
        {
            seg[i].drop = i > 0;
            seg[i].init(*a.params.getParameter(sid[i]), *slist[i]);
            addAndMakeVisible(seg[i]);
        }
        const char* cid[] = { "speed", "arpmode", "filter" };
        const StringArray* lists[] = { &speeds, &modes, &filters };
        for (int i = 0; i < 3; ++i)
        {
            combo[i].addItemList(*lists[i], 1);
            if (i < 2) addAndMakeVisible(combo[i]);
            if (i > 0) comboAt[i] = std::make_unique<State::ComboBoxAttachment>(a.params, cid[i], combo[i]);
        }
        const char* kid[] = { "length", "baseoct", "gate", "strum", "shuffle", "strumms", "human", "humsep", "humvel", "release", "position", "octaves" };
        for (int i = 0; i < 12; ++i)
        {
            knob[i].setSliderStyle(Slider::RotaryHorizontalVerticalDrag);
            knob[i].setTextBoxStyle(Slider::NoTextBox, false, 0, 0);
            addAndMakeVisible(knob[i]);
            knobAt[i] = std::make_unique<State::SliderAttachment>(a.params, kid[i], knob[i]);
        }
        const char* names[] = { "SECTION", "METER", "HOLD START", "QUANTIZE", "MODE", "FILTER", "LENGTH", "OCTAVE", "GATE", "STRUM", "SHUFFLE", "STRUM MS", "HUM TIME", "SEPARATION", "HUM VEL", "RELEASE", "POSITION", "RANGE" };
        for (int i = 0; i < 18; ++i)
        {
            labels[i].setText(names[i], dontSendNotification);
            labels[i].setFont(uiFont(11.0f, true).withExtraKerningFactor(0.12f));
            labels[i].setJustificationType(i < 6 ? Justification::centredLeft : Justification::centred);
            addAndMakeVisible(labels[i]);
        }
        fillSpeeds();
        combo[0].onChange = [this]
        {
            const int id = combo[0].getSelectedId();
            if (id >= 100) loadGroove(grids[id - 100], false);
            else if (id > 0) { a.gCount = 0; setParam("speed", (float) (id - 1)); }
        };
        oneBar.onClick = [this]
        {
            if (a.gCount > 0) { setParam("length", (float) a.gCount.load()); return; }
            const int m = a.get("meter");
            knob[0].setValue(jlimit(1, STEPS, roundToInt(meterNum[m] * 4.0 / meterDen[m] / speedLen[a.get("speed")])), sendNotificationSync);
        };
        seg[1].onUser = [this] { oneBar.onClick(); };
        hold.setClickingTogglesState(true);
        holdAt = std::make_unique<State::ButtonAttachment>(a.params, "hold", hold);
        clear.onClick = [this] { if (a.get("section") > 2) { if (a.get("section") == P_BASS) for (int i = 0; i < STEPS; ++i) { a.bass[i] = 0; a.btie[i] = 0; } return; } for (int i = 0; i < STEPS; ++i) { if (roll.drums()) { a.drum[i] = 0; a.resetLanes(); } else if (roll.guitar()) a.gtr[i] = 0; else { a.aon[i] = 0; a.atie[i] = 0; a.amute[i] = 0; a.pan[i] = 64; a.slide[i] = 0; } } };
        midiOut.onClick = [this] { exportMidi(); };
        exp.onClick = [this] { arranger.onPresets(); };
        imp.onClick = [this] { arranger.onPresets(); };
        for (auto* c : std::initializer_list<Component*> { &hold, &clear, &oneBar, &midiOut, &imp, &exp, &roll }) addAndMakeVisible(c);
        for (auto* c : std::initializer_list<Component*> { &chordView, &bassView, &loopView }) addChildComponent(c);
        addAndMakeVisible(mixer);
        addAndMakeVisible(arranger);
        setWantsKeyboardFocus(true);
        arranger.onChange = [this] { pats.refresh(); repaint(); };
        arranger.onSamples = [this] { showPage(samplePage); };
        arranger.onPresets = [this] { presetPage.refresh(); showPage(presetPage); };
        addAndMakeVisible(arranger.shift); addAndMakeVisible(arranger.map);
        colourise();
        mixer.onSelect = [this](int part) { setParam("section", (float) part); };
        sens.setClickingTogglesState(true);
        sensAt = std::make_unique<State::ButtonAttachment>(a.params, "sens", sens);
        midiIn.onClick = [this] { importMidi(); };
        addAndMakeVisible(sens); addAndMakeVisible(midiIn);
        for (int i = 0; i < BARS; ++i) { bars[i].onClick = [this, i] { chordMenu(i); }; addChildComponent(bars[i]); }
        startTimerHz(10);
        for (auto* b : { &instBtn, &openBtn, &scanBtn }) addAndMakeVisible(b);
        openBtn.onClick = [this] { a.openInstrument(a.get("section")); };
        scanBtn.onClick = [this]
        {
            for (auto* f : a.formats.getFormats())
                if (f->getName() == "VST3")
                    scanner = std::make_unique<PluginDirectoryScanner>(a.known, *f, f->getDefaultLocationsToSearch(),
                                                                       true, Arp::dataDir().getChildFile("scan-crashed.txt"));
        };
        instBtn.onClick = [this] { instrumentMenu(); };
        addChildComponent(pats);
        addChildComponent(arpView);
        pats.onUse = [this] { setParam("section", 2.0f); roll.repaint(); };
        addAndMakeVisible(fx);
        addChildComponent(page);
        addChildComponent(samplePage); addChildComponent(presetPage);
        samplePage.onBack = [this] { samplePage.setVisible(false); repaint(); };
        presetPage.onBack = [this] { presetPage.setVisible(false); repaint(); };
        presetPage.onImport = [this] { file(false); };
        page.onBack = [this] { page.setVisible(false); repaint(); };
        addAndMakeVisible(settings); settings.onClick = [this] { settingsMenu(); };
        addChildComponent(about);
        fx.draw = [this](Graphics& g)
        {
            const float t = (float) (Time::getMillisecondCounter() % 1000000) * 0.001f;
            const float w = (float) getWidth(), h = (float) getHeight();
            if (! about.isVisible())
            {
                Graphics::ScopedSaveState keep(g);
                g.excludeClipRegion(pats.getBounds());   // don't paint over the pattern slots
                drawSidebar(g);
            }
            if (! about.isVisible())
            {
                woodCheek(g, { 0.0f, 0.0f, 8.0f, (float) getHeight() });
                woodCheek(g, { (float) getWidth() - 8.0f, 0.0f, 8.0f, (float) getHeight() });
            }
        if (gTheme == 0) {
            rgbEdge(g, { SIDE + 10.0f, 64.0f, w - SIDE - 20, 252.0f }, t, 0.0f);
            rgbEdge(g, roll.getBounds().expanded(8).toFloat(), t, 0.33f);
            rgbEdge(g, { SIDE + 10.0f, h - 54, w - SIDE - 20, 50.0f }, t, 0.66f); }
            const Colour col = Colour::fromHSV(std::fmod(t * 0.07f, 1.0f), 0.6f, 1.0f, 1.0f);
            g.setGradientFill(ColourGradient(col.withAlpha(0.45f), 36.0f, 31.0f, col.withAlpha(0.0f), 68.0f, 31.0f, true));
            if (gTheme == 0) g.fillEllipse(4.0f, -1.0f, 64.0f, 64.0f);
            g.setColour(noteCol); g.drawImageWithin(logo, 18, 13, 36, 36, RectanglePlacement::centred, true);
            const bool playing = a.playStep.load() >= 0;
            for (int i = 0; i < (gTheme == 0 ? 12 : 0); ++i)   // equaliser dots, taller while playing
            {
                const float v = 0.5f + 0.5f * std::sin(t * (playing ? 7.0f : 2.0f) + i * 0.7f);
                const float bh = 5.0f + v * (playing ? 22.0f : 8.0f);
                g.setColour(noteCol.withAlpha(0.5f + 0.5f * v));
                g.fillRoundedRectangle(w * 0.5f - 230 + i * 10, 32 - bh * 0.5f, 6.0f, bh, 3.0f);
            }
        };
        logo = ImageCache::getFromMemory(BinaryData::logo_png, BinaryData::logo_pngSize);
        sign = ImageCache::getFromMemory(BinaryData::sign_png, BinaryData::sign_pngSize);
        setResizable(true, true);
        about.logo = logo;
        setResizeLimits(1040, 760, 1800, 1100);
        setSize(1120, 920);
        restyle();
    }
    ~Editor() override { for (auto& h : a.host) h.window.reset(); setLookAndFeel(nullptr); }

    static File settingsFile() { return Arp::dataDir().getChildFile("settings-v29.txt"); }
    void restyle()
    {
        applyTheme();
        const bool m = gTheme == 1;
        look.setColour(ComboBox::backgroundColourId, th(0xff0e1a25)); look.setColour(ComboBox::outlineColourId, line);
        look.setColour(ComboBox::textColourId, light); look.setColour(ComboBox::arrowColourId, accent);
        look.setColour(PopupMenu::backgroundColourId, panel); look.setColour(PopupMenu::highlightedBackgroundColourId, accent.darker(0.2f));
        look.setColour(Label::textColourId, m ? text : dim);
        look.setColour(TextButton::textColourOnId, m ? accent : Colours::white);
        const char* names[] = { "SECTION", "METER", "HOLD START", "QUANTIZE", "MODE", "FILTER", "LENGTH", "OCTAVE", "GATE", "STRUM", "SHUFFLE", "STRUM MS", "HUM TIME", "SEPARATION", "HUM VEL", "RELEASE", "POSITION", "RANGE" };
        for (int i = 0; i < 18; ++i)
        {
            labels[i].setText(tr(names[i]), dontSendNotification);
            labels[i].setFont(uiFont(11.0f, true).withExtraKerningFactor(gLang ? 0.0f : 0.12f));
        }
        TextButton* b[] = { &hold, &clear, &oneBar, &midiOut, &midiIn, &imp, &exp, &sens, &openBtn, &scanBtn, &settings };
        const char* en[] = { "HOLD", "CLEAR", "1 BAR", "EXPORT MIDI", "IMPORT MIDI", "LOAD PRESET", "SAVE PRESET", "VEL SENS", "OPEN", "SCAN", "SETTINGS" };
        for (int i = 0; i < 11; ++i) b[i]->setButtonText(tr(en[i]));
        setResizeLimits(1280, 760, 1800, 1100);
        setSize(jmax(1340, getWidth()), getHeight());
        sendLookAndFeelChange(); arpView.sync(); about.resized(); resized(); pats.resized(); pats.repaint(); repaint();
    }
    void settingsMenu()
    {
        PopupMenu m, theme, lang;
        m.setLookAndFeel(&look);
        theme.addItem(15, tr("Stage"), true, gAccent == 5); theme.addItem(14, tr("Night"), true, gAccent == 4); theme.addItem(13, tr("Rosewood"), true, gAccent == 3); theme.addItem(10, tr("Green"), true, gAccent == 0); theme.addItem(11, tr("Purple"), true, gAccent == 1); theme.addItem(12, tr("Blue"), true, gAccent == 2);
        lang.addItem(3, "English", true, gLang == 0); lang.addItem(4, String::fromUTF8("فارسی"), true, gLang == 1);
        m.addSubMenu(tr("Theme"), theme); m.addSubMenu(tr("Language"), lang); m.addItem(5, tr("About"));
        m.showMenuAsync(PopupMenu::Options().withTargetComponent(settings), [safe = Component::SafePointer<Editor>(this)](int id)
        {
            if (safe == nullptr || id == 0) return;
            if (id == 5) { safe->about.setVisible(true); safe->about.toFront(false); return; }
            if (id >= 10) gAccent = id - 10; else gLang = id - 3;
            settingsFile().replaceWithText(String(gAccent) + " " + String(gLang));
            safe->restyle();
        });
    }
    void instrumentMenu()
    {
        const int part = a.get("section");
        if (part == P_LOOP) return;
        const auto types = a.known.getTypes();
        std::map<String, PopupMenu> makers;
        for (int i = 0; i < types.size(); ++i)
            if (types[i].isInstrument && types[i].name != "SAHRA ARP" && types[i].name != "SAHRA ARRANGER" && types[i].name != "SAHARA ARRANGER")
                makers[types[i].manufacturerName].addItem(i + 1, types[i].name);
        PopupMenu m;
        m.setLookAndFeel(&look);
        m.addItem(100000, makers.empty() ? "- none (press SCAN first)" : "- none (MIDI out only)");
        for (auto& kv : makers) m.addSubMenu(kv.first, kv.second);
        m.showMenuAsync(PopupMenu::Options().withTargetComponent(instBtn),
            [safe = Component::SafePointer<Editor>(this), types, part](int id)
            {
                if (safe == nullptr || id == 0) return;
                if (id == 100000) safe->a.removeInstrument(part);
                else safe->a.loadInstrument(part, types[id - 1]);
            });
    }
    void timerCallback() override
    {
        if (scanner != nullptr)
        {
            String name;
            const bool more = scanner->scanNextFile(true, name);
            scanBtn.setButtonText(String(roundToInt(scanner->getProgress() * 100)) + "%");
            if (auto xml = a.known.createXml()) xml->writeTo(Arp::dataDir().getChildFile("plugins.xml"));
            if (!more) { scanner.reset(); scanBtn.setButtonText(tr("SCAN")); }
        }
        const int part = a.get("section");
        auto* inst = a.host[part].inst.get();
        instBtn.setButtonText(String(partName[part]) + ": " + (inst != nullptr ? inst->getName() : tr("INSTRUMENT")));
        instBtn.setEnabled(part != P_LOOP);
        openBtn.setEnabled(inst != nullptr);
        if (!combo[0].isPopupActive())
        {
            if (a.gCount > 0) combo[0].setText(a.gName, dontSendNotification);
            else combo[0].setSelectedId(a.get("speed") + 1, dontSendNotification);
        }
        for (int i = 0; i < BARS; ++i)
        {
                        const int value = a.barChord[i].load(), id = value % 100 - 1;
            String name = String(i + 1);
            if (id >= 0)
            {
                static const int iv[6][3] = {{0,4,7},{0,3,7},{0,4,7},{0,4,7},{0,3,7},{0,5,7}};
                int pitch = 0;
                const int k = bassTone(id, value / 100, 12 * (a.get("baseoct") + 2), pitch);
                name = roots[id / 6] + quals[id % 6] + (k ? "/" + roots[(id / 6 + iv[id % 6][k]) % 12] : String());
            }
            const bool now = a.playSlot.load() == i;
            bars[i].setButtonText((now ? String::fromUTF8("\xe2\x96\xb6 ") : String()) + name + "\n" + MidiMessage::getMidiNoteName(KEY1 + i, true, true, 3));
            bars[i].setToggleState(id >= 0, dontSendNotification);
            bars[i].setColour(TextButton::textColourOffId, gTheme == 1 ? Colour(0xffe08a45) : th(0xffb8b8b8));
            bars[i].setColour(TextButton::textColourOnId, now ? accent : gTheme == 1 ? Colour(0xffffb37a) : Colours::white);
        }
        pats.refresh();
        updateControls();
        showViews();
        if (shownSection != a.get("section"))
        {
            shownSection = a.get("section");
            if (gAccent == 5) noteCol = Colour(partHue[shownSection]);   // the editor follows the part
            resized(); repaint(); sendLookAndFeelChange();
        }
    }
    void chordMenu(int bar)
    {
        PopupMenu m;
        m.setLookAndFeel(&look);
        m.addItem(1000, "- (empty)");
        const int value = a.barChord[bar].load();
        if (value > 0)
        {
            const char* names[] = { "Bass: Auto (smooth)", "Bass: Root", "Bass: 3rd (1st inversion)", "Bass: 5th (2nd inversion)" };
            for (int k = 0; k < 4; ++k) m.addItem(2000 + k, names[k], true, value / 100 == k);
            m.addSeparator();
        }
        for (int r = 0; r < 12; ++r)
        {
            PopupMenu sub;
            for (int q = 0; q < 6; ++q) sub.addItem(1 + r * 6 + q, roots[r] + quals[q]);
            m.addSubMenu(roots[r], sub);
        }
        m.showMenuAsync(PopupMenu::Options().withTargetComponent(bars[bar]), [safe = Component::SafePointer<Editor>(this), bar](int id)
        { if (safe == nullptr || id <= 0) return;
          const int old = safe->a.barChord[bar].load();
          safe->a.barChord[bar] = id >= 2000 ? old % 100 + 100 * (id - 2000) : id == 1000 ? 0 : id; });
    }
    void setParam(const char* id, float value)
    {
        auto* p = a.params.getParameter(id);
        p->setValueNotifyingHost(p->convertTo0to1(value));
    }
    Array<File> grids;
    static File gridDir()
    {
        auto d = File::getSpecialLocation(File::userDocumentsDirectory).getChildFile("SAHRA ARP/Grids");
        d.createDirectory();
        return d;
    }
    void fillSpeeds()
    {
        combo[0].clear(dontSendNotification);
        combo[0].addItemList(speeds, 1);
        grids = gridDir().findChildFiles(File::findFiles, false, "*.mid;*.midi");
        if (!grids.isEmpty()) combo[0].addSectionHeading("MIDI grids");
        for (int i = 0; i < grids.size(); ++i) combo[0].addItem(grids[i].getFileNameWithoutExtension(), 100 + i);
    }
    void importMidi()
    {
        chooser = std::make_unique<FileChooser>("Import MIDI", File(), "*.mid;*.midi");
        chooser->launchAsync(FileBrowserComponent::openMode | FileBrowserComponent::canSelectFiles, [this](const FileChooser& fc)
        {
            const auto src = fc.getResult();
            if (!src.existsAsFile()) return;
            const auto copy = gridDir().getChildFile(src.getFileName());
            if (copy != src) src.copyFileTo(copy);
            fillSpeeds();
            loadGroove(copy, true);
        });
    }
    // every note start in the file becomes its own grid line
    void loadGroove(const File& file, bool withNotes)
    {
        FileInputStream in(file);
        MidiFile mf;
        if (!in.openedOk() || !mf.readFrom(in) || mf.getTimeFormat() <= 0) return;
        const double tpq = mf.getTimeFormat();
        struct N { double on, off; int note, vel; };
        std::vector<N> notes;
        int num = 0, den = 4;
        for (int t = 0; t < mf.getNumTracks(); ++t)
        {
            MidiMessageSequence seq(*mf.getTrack(t));
            seq.updateMatchedPairs();
            for (auto* e : seq)
            {
                const auto& msg = e->message;
                if (msg.isTimeSignatureMetaEvent() && num == 0) msg.getTimeSignatureInfo(num, den);
                if (msg.isNoteOn() && e->noteOffObject != nullptr)
                    notes.push_back({ msg.getTimeStamp() / tpq, e->noteOffObject->message.getTimeStamp() / tpq, msg.getNoteNumber(), msg.getVelocity() });
            }
        }
        if (notes.empty()) return;
        for (int i = 0; i < meters.size(); ++i) if (meterNum[i] == num && meterDen[i] == den) setParam("meter", (float) i);
        std::sort(notes.begin(), notes.end(), [](const N& x, const N& y) { return x.on < y.on; });
        std::vector<double> pos;
        double end = 0; int low = 127;
        for (auto& n : notes)
        {
            if (pos.empty() || n.on - pos.back() > 0.04) pos.push_back(n.on);   // chord = one line
            end = jmax(end, n.off); low = jmin(low, n.note);
        }
        const int count = jmin(STEPS, (int) pos.size());
        const int m = a.get("meter");
        const double bar = meterNum[m] * 4.0 / meterDen[m];
        double total = bar * jmax(1.0, std::ceil(end / bar - 0.05));
        if ((int) pos.size() > count) total = bar * (std::floor(pos[(size_t) count - 1] / bar) + 1);
        total = jmax(total, pos[(size_t) count - 1] + 0.05);
        a.gCount = 0;
        for (int i = 0; i < count; ++i) a.gPos[i] = pos[(size_t) i];
        a.gLen = total;
        a.gName = file.getFileNameWithoutExtension();
        a.gCount = count;
        setParam("length", (float) count);
        if (!withNotes || a.get("section") > 2) return;
        if (a.get("section") == 2)
        {
            for (auto& d : a.drum) d = 0;
            a.resetLanes();
            for (auto& n : notes)
            {
                int k = 0;
                while (k + 1 < count && pos[(size_t) k + 1] <= n.on + 0.001) ++k;
                int row = 0;
                while (row < a.drumRows.load() && a.drumNote[row].load() != n.note) ++row;
                if (row == a.drumRows.load()) row = a.addDrumRow(n.note);
                if (row >= 0) { a.drum[k] |= Arp::bit(row); a.dvel[row][k] = n.vel; }
            }
            return;
        }
        const bool gtrOn = a.get("section") == 1;
        for (int i = 0; i < STEPS; ++i) { if (gtrOn) a.gtr[i] = 0; else { a.aon[i] = 0; a.atie[i] = 0; a.amute[i] = 0; } }
        for (auto& n : notes)
        {
            int k = 0;
            while (k + 1 < count && pos[(size_t) k + 1] <= n.on + 0.001) ++k;
            a.vel[k] = n.vel;
            if (gtrOn) { a.gtr[k] = 128; continue; }
            const int row = jlimit(0, 48, 24 + n.note - low);   // lowest note of the file = offset 0
            a.aon[k] |= Arp::bit(row);
            for (int j = k + 1; j < count && pos[(size_t) j] < n.off - 0.04; ++j) { a.aon[j] |= Arp::bit(row); a.atie[j] |= Arp::bit(row); }
        }
        if (!gtrOn) return;
        for (int b = 0; b < BARS; ++b)
        {
            int pcs = 0, bass = 128;
            for (auto& n : notes) if (n.on >= b * bar - 0.05 && n.on < (b + 1) * bar - 0.05)
            { pcs |= 1 << (n.note % 12); bass = jmin(bass, n.note); }
            a.barChord[b] = pcs ? 1 + detectChord(pcs, bass % 12) : 0;
        }
    }
    static File presetDir()
    {
        auto d = File::getSpecialLocation(File::userDocumentsDirectory).getChildFile("SAHRA ARP/Presets");
        d.createDirectory();
        return d;
    }
    void exportMidi()   // Seq pattern as a MIDI file, root = C3
    {
        chooser = std::make_unique<FileChooser>("Export MIDI", File(), "*.mid");
        chooser->launchAsync(FileBrowserComponent::saveMode | FileBrowserComponent::canSelectFiles, [this](const FileChooser& fc)
        {
            if (fc.getResult() == File()) return;
            const double len = speedLen[a.get("speed")] * 960;
            MidiMessageSequence seq;
            for (int i = 0; i < a.get("length"); ++i)
                for (int r = 0; r < 49; ++r)
                {
                    const uint64 b = Arp::bit(r);
                    if (!(a.aon[i].load() & b) || ((a.atie[i].load() | a.amute[i].load()) & b)) continue;
                    int k = 1;
                    while (i + k < a.get("length") && (a.atie[i + k].load() & a.aon[i + k].load() & b)) ++k;
                    const double at = a.stepStart(i, len / 960, 0.0) * 960;
                    const bool glide = a.slide[(i + k) % a.get("length")].load() != 0;
                    seq.addEvent(MidiMessage::controllerEvent(1, 10, a.pan[i].load()), at);
                    seq.addEvent(MidiMessage::controllerEvent(1, 65, a.slide[i].load() ? 127 : 0), at);
                    seq.addEvent(MidiMessage::noteOn(1, 36 + r, (uint8) a.vel[i].load()), at);
                    seq.addEvent(MidiMessage::noteOff(1, 36 + r), a.stepStart(i + k, len / 960, 0.0) * 960 + (glide ? 40 : -1));
                }
            if (a.get("section") == 2)
            {
                seq.clear();
                for (int i = 0; i < a.get("length"); ++i)
                    for (int r = 0; r < a.drumRows.load(); ++r) if (a.drum[i].load() & Arp::bit(r))
                    {
                        const double t0 = a.stepStart(i, len / 960, 0.0) * 960, step = a.stepStart(i + 1, len / 960, 0.0) * 960 - t0;
                        const int reps = a.lane(1, r, i).load();
                        const double part = step / reps, t = t0 + step * a.lane(3, r, i).load() / 100.0;
                        for (int k = 0; k < reps; ++k)
                        {
                            seq.addEvent(MidiMessage::noteOn(1, a.drumNote[r].load(), (uint8) a.dvel[r][i].load()), t + k * part);
                            seq.addEvent(MidiMessage::noteOff(1, a.drumNote[r].load()), t + k * part + jmax(1.0, part * a.get("gate") * a.lane(4, r, i).load() / 10000.0 - 1));
                        }
                    }
            }
            if (a.get("section") == 1) seq = a.guitarSequence();
            if (a.get("section") == P_CHORD || a.get("section") == P_BASS) seq = a.backingSequence(a.get("section") == P_BASS);
            seq.sort();
            MidiFile mf; mf.setTicksPerQuarterNote(960); mf.addTrack(seq);
            auto f = fc.getResult().withFileExtension("mid");
            f.deleteFile();
            FileOutputStream os(f);
            if (os.openedOk()) mf.writeTo(os);
        });
    }
    void file(bool save)
    {
        chooser = std::make_unique<FileChooser>(save ? "Export preset" : "Import preset", presetDir(), "*.sahra");
        const int flags = save ? FileBrowserComponent::saveMode | FileBrowserComponent::warnAboutOverwriting
                               : FileBrowserComponent::openMode;
        chooser->launchAsync(flags | FileBrowserComponent::canSelectFiles, [this, save](const FileChooser& fc)
        {
            auto f = fc.getResult();
            if (f == File()) return;
            MemoryBlock data;
            if (save) { a.getStateInformation(data); f.withFileExtension("sahra").replaceWithData(data.getData(), data.getSize()); }
            else if (f.loadFileAsData(data)) a.setStateInformation(data.getData(), (int) data.getSize());
        });
    }
    static constexpr int SIDE = 240;
    int side() const { return SIDE; }
    Rectangle<int> group[4];
    static bool isAudio(const String& f) { return File(f).hasFileExtension("wav;mp3"); }
    bool isInterestedInFileDrag(const StringArray& files) override
    {
        for (auto& f : files) if (isAudio(f)) return true;
        return false;
    }
    bool over(Component& c, Point<int> p) { return c.isVisible() && getLocalArea(&c, c.getLocalBounds()).contains(p); }
    // where a dropped file goes: a sample slot, or the loop of a scene
    void filesDropped(const StringArray& files, int x, int y) override
    {
        File file;
        for (auto& f : files) if (isAudio(f)) { file = File(f); break; }
        if (file == File()) return;
        const Point<int> at(x, y);
        auto sample = [this, &file](int slot)
        { samplePage.error = a.samples.load(slot, file) ? String() : String("Could not read that file (WAV or MP3, up to 60 seconds)."); if (samplePage.error.isNotEmpty()) showPage(samplePage); };
        auto loopTo = [this, &file](int sc)
        {
            const bool ok = a.loops[sc].load(file);
            loopView.error = ok ? String() : String("Could not read this file (WAV or MP3, up to 2 minutes).");
            if (!ok) setParam("section", (float) P_LOOP);
            loopView.repaint();
        };
        if (page.isVisible() || presetPage.isVisible()) return;
        if (samplePage.isVisible())
        {
            for (int i = 0; i < SampleBank::SLOTS; ++i)
                if (samplePage.getLocalArea(this, Rectangle<int>(x, y, 1, 1)).intersects(samplePage.line(i))) sample(i);
            return;
        }
        for (int i = 0; i < 4; ++i) if (over(arranger.pad[i], at)) return sample(SampleBank::FIRST_PAD + i);
        for (int sc = 0; sc < Arp::SCENES; ++sc) if (over(arranger.sc[sc], at))
        {
            if (const int slot = Arp::sampleSlot(sc); slot >= 0) return sample(slot);   // intro, fill, ending
            return loopTo(sc);   // variation
        }
        if (over(loopView, at) || over(mixer.name[P_LOOP], at) || over(seg[0], at))
        {
            loopTo(a.scene.load());
            setParam("section", (float) P_LOOP);
        }
    }
    void colourise()
    {
        for (int i = 0; i < PARTS; ++i)
        {
            const Colour hue(partHue[i]);
            tint(*seg[0].buttons[i], partHue[i]); tint(mixer.name[i], partHue[i]);
            for (auto* sl : { &mixer.vol[i], page.fader[i] }) { sl->setColour(Slider::thumbColourId, hue); sl->setColour(Slider::trackColourId, hue.withAlpha(0.45f)); }
            for (auto* m : { &mixer.m[i], &page.m[i] }) tint(*m, 0xffff5f63);
            for (auto* x : { &mixer.s[i], &page.s[i] }) tint(*x, 0xffffc53d);
            tint(mixer.syn[i], 0xff38d6cc);
        }
        for (auto& it : page.items) if (it.column < PARTS) tint(*it.s, partHue[it.column]);
        tint(arranger.sc[0], 0xff38d6cc); tint(arranger.sc[9], 0xffff5f63);
        for (int i = 1; i <= 4; ++i) { tint(arranger.sc[i], 0xff93e04c); tint(arranger.sc[i + 4], 0xffffa53d); tint(arranger.pad[i - 1], 0xffff6fc8); }
        tint(arranger.start, 0xff93e04c); tint(arranger.stop, 0xffff5f63);
        tint(arranger.shift, 0xffffc53d); tint(arranger.map, 0xff4fa8ff);
        tint(arranger.sampleBtn, 0xffff6fc8); tint(arranger.presetBtn, 0xffb58cff);
        tint(seg[1].pick, 0xff4fa8ff); tint(seg[2].pick, 0xffffc53d);
        for (auto* b : { &settings, &instBtn, &openBtn, &scanBtn }) tint(*b, 0xff4fa8ff);
        tint(hold, 0xffffc53d); tint(sens, 0xff38d6cc); tint(oneBar, 0xff93e04c); tint(clear, 0xffff5f63);
        tint(midiIn, 0xff4fa8ff); tint(midiOut, 0xff4fa8ff); tint(imp, 0xffb58cff); tint(exp, 0xffb58cff);
    }
    void showPage(Component& c)
    {
        c.setVisible(true); c.toFront(false); about.toFront(false);
    }
    bool keyPressed(const KeyPress& k) override
    {
        const int code = k.getKeyCode();
        if (const int t = a.learn.load(); t >= 0)
        {
            if (code == KeyPress::escapeKey) a.learn = -1; else a.assign(a.keyMap, t, code, 0);
            return true;
        }
        for (int t = 0; t < Arp::TARGETS; ++t) if (a.keyMap[t].load() == code) { a.perform(t); return true; }
        return false;
    }
    void updateControls()   // grey out whatever the current section does not use
    {
        const int sec = a.get("section");
        const bool used[] = { true, sec != 2, sec != 1, sec == 0, true, sec == 1, true, sec == 1, true, sec == 1, sec == 1, sec == 0 };
        for (int i = 0; i < 12; ++i) { knob[i].setEnabled(used[i]); labels[i + 6].setAlpha(used[i] ? 1.0f : 0.35f); }
        combo[1].setEnabled(sec == 0); labels[4].setAlpha(sec == 0 ? 1.0f : 0.35f);
    }
    Rectangle<float> discArea() const { return { 56.0f, (float) getHeight() - 242.0f, 128.0f, 128.0f }; }
    bool turning = false;
    void setMaster(Point<float> p)
    {
        const auto c = discArea().getCentre();
        const float angle = std::atan2(p.x - c.x, c.y - p.y), end = MathConstants<float>::pi * 0.75f;
        a.desk.masterVol = roundToInt(jlimit(0.0f, 1.0f, (angle + end) / (2 * end)) * 100.0f);
        repaint();
    }
    void mouseDrag(const MouseEvent& e) override { if (turning) setMaster(e.position); }
    void mouseUp(const MouseEvent&) override { turning = false; }
    void mouseDoubleClick(const MouseEvent& e) override
    {
        const float dist = e.position.getDistanceFrom(discArea().getCentre()), R = discArea().getWidth() * 0.5f;
        if (dist > R + 6 && dist < R + 30) a.desk.masterVol = 80;
    }
    void mouseWheelMove(const MouseEvent& e, const MouseWheelDetails& wheel) override
    {
        if (e.position.getDistanceFrom(discArea().getCentre()) < discArea().getWidth() * 0.5f + 30)
            a.desk.masterVol = jlimit(0, 100, a.desk.masterVol.load() + (wheel.deltaY > 0 ? 2 : -2));
    }
    void mouseDown(const MouseEvent& e) override
    {
        const float dist = e.position.getDistanceFrom(discArea().getCentre()), R = discArea().getWidth() * 0.5f;
        if (dist <= R + 4) showPage(page);
        else if (dist < R + 30) { turning = true; setMaster(e.position); }
    }
    void drawScreen(Graphics& g, Rectangle<float> r)   // small status display under the signature
    {
        const char* names[] = { "INTRO", "VAR 1", "VAR 2", "VAR 3", "VAR 4", "FILL 1", "FILL 2", "FILL 3", "FILL 4", "ENDING" };
        const int now = a.scene.load(), next = a.queued.load(), step = a.playStep.load();
        const Colour hue(now == 0 ? 0xff38d6cc : now == 9 ? 0xffff5f63 : now >= 5 ? 0xffffa53d : 0xff93e04c);
        g.setColour(Colour(0xff030405)); g.fillRoundedRectangle(r, 8.0f);
        g.setColour(hue.withAlpha(0.45f)); g.drawRoundedRectangle(r, 8.0f, 1.2f);
        auto in = r.reduced(12, 10).toNearestInt();
        g.setColour(hue); g.setFont(displayFont(28.0f)); g.drawText(names[now], in.removeFromTop(38), Justification::centredLeft);
        g.setColour(dim); g.setFont(uiFont(11.0f, true));
        g.drawText(next >= 0 ? "NEXT: " + String(names[next]) : String(step >= 0 ? "PLAYING" : "STOPPED"), in.removeFromTop(18), Justification::centredLeft);
        auto row = [&](const String& label, const String& value, Colour colour)
        {
            auto line = in.removeFromTop(28);
            g.setColour(dim); g.setFont(uiFont(11.0f, true)); g.drawText(label, line, Justification::centredLeft);
            g.setColour(colour); g.setFont(uiFont(17.0f, true)); g.drawText(value, line, Justification::centredRight);
        };
        in.removeFromTop(6);
        const int m = a.get("meter"), id = a.shownChord.load() - 1;
        row("TEMPO", String(a.bpmNow.load(), 1), Colour(0xffffc53d));
        row("METER", String(meterNum[m]) + "/" + String(meterDen[m]), Colour(0xff4fa8ff));
        row("CHORD", step >= 0 && id >= 0 ? roots[id / 6] + quals[id % 6] : String("-"), Colour(0xffb58cff));
        // one light per beat
        const double bar = meterNum[m] * 4.0 / meterDen[m], beat = 4.0 / meterDen[m];
        const int beats = meterNum[m], on = step < 0 ? -1 : (int) (std::fmod(step * speedLen[a.get("speed")], bar) / beat);
        auto lights = in.removeFromTop(20);
        const int w = lights.getWidth() / beats;
        for (int i = 0; i < beats; ++i)
        {
            g.setColour(i == on ? (i == 0 ? Colour(0xffff5f63) : hue) : Colours::white.withAlpha(0.09f));
            g.fillRoundedRectangle(lights.removeFromLeft(w).reduced(2, 6).toFloat(), 3.0f);
        }
    }
    void drawSidebar(Graphics& g)
    {
        const float h = (float) getHeight();
        const bool neon = gTheme != 1;
        ColourGradient plate(Colour(neon ? 0xff1d3347 : 0xff747578), 0, 64, Colour(neon ? 0xff070d15 : 0xff252628), 0, h, false);
        plate.addColour(0.3, Colour(neon ? 0xff152839 : 0xff5c5d60));
        if (gTheme == 2) plate = ColourGradient(panel, 0, 64, panel, 0, h, false);
        g.setGradientFill(plate);
        g.fillRect(0.0f, 64.0f, (float) SIDE - 2, h - 64);
        brushed(g, { 0.0f, 64.0f, (float) SIDE - 2, h - 64 }, 0.2f);
        g.setColour(noteCol);   // signature straight on the panel, no frame
        g.setImageResamplingQuality(Graphics::highResamplingQuality);
        g.drawImage(sign, Rectangle<float>(10, 76, SIDE - 22, 148), RectanglePlacement::centred, true);
        screw(g, 18, h - 86); screw(g, SIDE - 16, h - 86);

        // big 3D selector: shadow, knurled collar, chrome bevel, domed cap
        const auto d = discArea();
        const auto c = d.getCentre();
        const float R = d.getWidth() * 0.5f;
        auto ring = [&](float rad, float dy = 0) { return Rectangle<float>(c.x - rad, c.y - rad + dy, 2 * rad, 2 * rad); };
        {   // volume ring around the dial
            const float end = MathConstants<float>::pi * 0.75f, value = a.desk.masterVol.load() / 100.0f, rr = R + 15;
            Path track, arc;
            track.addCentredArc(c.x, c.y, rr, rr, 0.0f, -end, end, true);
            arc.addCentredArc(c.x, c.y, rr, rr, 0.0f, -end, -end + 2 * end * value, true);
            const PathStrokeType wide(7.0f, PathStrokeType::curved, PathStrokeType::rounded);
            g.setColour(Colours::black); g.strokePath(track, PathStrokeType(10.0f, PathStrokeType::curved, PathStrokeType::rounded));
            g.setColour(Colours::white.withAlpha(0.08f)); g.strokePath(track, wide);
            g.setGradientFill(ColourGradient(Colour(0xff38d6cc), c.x - rr, c.y, Colour(0xffff5f63), c.x + rr, c.y, false));
            g.strokePath(arc, wide);
            const float at = -end + 2 * end * value;
            g.setColour(Colours::white); g.fillEllipse(c.x + std::sin(at) * rr - 5, c.y - std::cos(at) * rr - 5, 10, 10);
            g.setFont(uiFont(11.0f, true)); g.setColour(dim);
            g.drawText("VOL " + String(a.desk.masterVol.load()), (int) c.x - 40, (int) (c.y + R + 6), 80, 16, Justification::centred);
        }
        // raised dial: soft shadow, side wall, bevel and domed cap
        for (int i = 10; i > 0; --i) { g.setColour(Colours::black.withAlpha(0.11f)); g.fillEllipse(ring(R + i * 0.7f, 3.0f + i * 0.7f)); }
        g.setGradientFill(ColourGradient(Colour(0xff4a4e57), c.x, c.y - R, Colour(0xff050608), c.x, c.y + R, false));
        g.fillEllipse(ring(R));
        g.setGradientFill(ColourGradient(Colour(0xff777d89), c.x - R * 0.6f, c.y - R * 0.7f, Colour(0xff0c0d10), c.x + R * 0.6f, c.y + R * 0.7f, false));
        g.fillEllipse(ring(R - 4));
        ColourGradient dome(Colour(0xff3b404a), c.x - R * 0.3f, c.y - R * 0.45f, Colour(0xff0d0f13), c.x + R * 0.75f, c.y + R * 0.75f, true);
        g.setGradientFill(dome); g.fillEllipse(ring(R - 10));
        g.setGradientFill(ColourGradient(Colours::white.withAlpha(0.2f), c.x, c.y - R + 12, Colours::white.withAlpha(0.0f), c.x, c.y - 6, false));
        g.fillEllipse(c.x - R * 0.56f, c.y - R + 13, R * 1.12f, R * 0.62f);
        g.setFont(displayFont(22.0f));
        g.setColour(Colours::black); g.drawText("MIXER", d.toNearestInt().translated(0, 2), Justification::centred);
        g.setColour(Colours::white); g.drawText("MIXER", d.toNearestInt(), Justification::centred);
        drawScreen(g, { 16.0f, 242.0f, SIDE - 34.0f, jmin(192.0f, c.y - R - 36.0f - 242.0f) });
        g.setColour(Colour(0xff121419)); g.fillRoundedRectangle(12, h - 74, SIDE - 26, 24, 3);
        g.setColour(text); g.setFont(uiFont(13.0f)); g.drawText(a.gName.isEmpty() ? String("Default") : a.gName, 16, (int) h - 74, SIDE - 34, 24, Justification::centred);
        g.setColour(dim); g.setFont(displayFont(22.0f)); g.drawText("SAHRA", 12, (int) h - 44, SIDE - 26, 34, Justification::centred);
    }
    void paint(Graphics& g) override
    {
        const float w = (float) getWidth(), h = (float) getHeight(), x0 = (float) side();
        g.fillAll(bg);
        if (gTheme == 1)
        {
            g.setGradientFill(ColourGradient(Colour(0xff808185), 0, 0, Colour(0xff626366), 0, 62, false));
            g.fillRect(0.0f, 0.0f, w, 62.0f);
            brushed(g, { 0.0f, 0.0f, w, 62.0f }, 0.22f);
        }
        auto card = [&](Rectangle<float> r)
        {
            g.setGradientFill(ColourGradient(th(0xff1a2e3c), 0, r.getY(), th(0xff111f2c), 0, r.getBottom(), false));
            const float corner = gTheme == 1 ? 6.0f : 14.0f;
            if (gTheme == 1) g.setGradientFill(ColourGradient(Colour(0xff2c2d2f), r.getCentreX(), r.getCentreY(), Colour(0xff1b1c1e), r.getX(), r.getY(), true));
            g.fillRoundedRectangle(r, corner);
            brushed(g, r.reduced(3), 0.09f);
            g.setColour(gTheme == 1 ? Colour(0xff15161a) : th(0xff2a4152)); g.drawRoundedRectangle(r, corner, gTheme == 1 ? 2.0f : 1.0f);
        };
        card({ x0 + 10, 64.0f, w - x0 - 20, 252.0f });
        card(roll.getBounds().expanded(8).toFloat());
        card({ x0 + 10, h - 54, w - x0 - 20, 50.0f });
        if (gAccent == 5)   // stage: brushed front panel
        {
            g.setGradientFill(ColourGradient(Colour(0xff181a1f), 0, 0, Colour(0xff0b0c0f), 0, 62, false));
            g.fillRect(0.0f, 0.0f, w, 62.0f);
            brushed(g, { 0.0f, 0.0f, w, 62.0f }, 0.16f);
            g.setColour(noteCol.withAlpha(0.8f)); g.fillRect(0.0f, 62.0f, w, 1.5f);
        }
        if (gAccent == 4)   // night: a clear frame around every control block
        {
            g.setColour(Colours::white.withAlpha(0.13f));
            for (int i = 0; i < 3; ++i)
            {
                g.drawRoundedRectangle(labels[i].getBounds().getUnion(seg[i].getBounds()).toFloat().expanded(5.0f, 2.0f), 8.0f, 1.0f);
            }
            for (auto& m : group) g.drawRoundedRectangle(m.toFloat().expanded(2.0f), 7.0f, 1.0f);
        }
        screw(g, x0 + 17, 71); screw(g, w - 17, 71); screw(g, x0 + 17, 309); screw(g, w - 17, 309);
        const char* titles[] = { "MAIN", "GROOVE", "ARP", "GUITAR" };
        for (int i = 0; i < 4; ++i)   // engraved knob modules
        {
            const auto m = group[i].toFloat();
            g.setColour(Colours::black.withAlpha(0.28f)); g.fillRoundedRectangle(m, 5);
            g.setColour(Colours::white.withAlpha(0.14f)); g.drawRoundedRectangle(m, 5, 1.0f);
            const bool live = i < 2 || (i == 2 && a.get("section") == 0) || (i == 3 && a.get("section") == 1);
            const uint32 moduleHue[] = { 0xff4fa8ff, 0xffffc53d, partHue[P_ARP], partHue[P_GTR] };
            g.setColour(Colour(moduleHue[i]).withAlpha(live ? 0.95f : 0.3f)); g.setFont(uiFont(10.0f, true).withExtraKerningFactor(0.2f));
            g.drawText(tr(titles[i]), group[i].withHeight(15), Justification::centred);
        }
        drawSidebar(g);
        const Colour ink = gTheme == 1 ? Colour(0xff0f1011) : noteCol;
        g.setColour(ink); g.setFont(displayFont(20.0f));
        g.drawText("SAHRA ARRANGER", 76, 8, 320, 30, Justification::centredLeft);
        g.setColour(gTheme == 1 ? ink : dim); g.setFont(uiFont(10.0f, true).withExtraKerningFactor(0.25f));
        g.drawText("ARP + GUITAR + CHORD + BASS + DRUM + LOOP", 77, 38, 300, 16, Justification::centredLeft);
    }
    void resized() override
    {
        auto r = getLocalBounds().withTrimmedLeft(side()).reduced(16, 0);
        fx.setBounds(getLocalBounds()); about.setBounds(getLocalBounds()); page.setBounds(getLocalBounds().withTrimmedTop(64));
        samplePage.setBounds(page.getBounds()); presetPage.setBounds(page.getBounds());
        settings.setBounds(getWidth() - 596, 16, 88, 30);
        instBtn.setBounds(getWidth() - 500, 16, 180, 30);
        openBtn.setBounds(getWidth() - 314, 16, 60, 30);
        scanBtn.setBounds(getWidth() - 250, 16, 62, 30);
        r.removeFromTop(68);
        auto row = r.removeFromTop(54);
        const int sw[] = { 480, 130, 150 };
        for (int i = 0; i < 3; ++i)
        {
            auto cell = row.removeFromLeft(sw[i]); row.removeFromLeft(16);
            labels[i].setBounds(cell.removeFromTop(18));
            seg[i].setBounds(cell);
        }
        // SHIFT and MAP sit apart, up on the right
        arranger.shift.setBounds(getWidth() - 16 - 168, 76, 80, 32);
        arranger.map.setBounds(getWidth() - 16 - 80, 76, 80, 32);
        r.removeFromTop(4);
        row = r.removeFromTop(90);
        {   // MODE sits right under ARP and QUANTIZE under GUITAR, same width as those keys
            const int w = (seg[0].getWidth() - 4) / 6, x = seg[0].getX() + 2;
            for (int i = 0; i < 2; ++i)
            {
                const int cx = x + (i == 1 ? 0 : w);   // combo[0] quantize, combo[1] mode
                labels[i + 3].setBounds(cx, row.getY() + 2, w, 18);
                combo[i].setBounds(cx + 1, row.getY() + 22, w - 2, 32);
            }
            const int left = x + 2 * w + 8;
            arranger.setBounds(left, row.getY(), row.getRight() - left, row.getHeight());
        }
        r.removeFromTop(6);
        row = r.removeFromTop(96);
        const int order[] = { 0, 1, 2, 4, 6, 8, 3, 11, 5, 7, 9, 10 }, count[] = { 3, 3, 2, 4 };
        const int gap = 8, kw = (r.getWidth() - 3 * gap) / 12;
        for (int gr = 0, n = 0; gr < 4; ++gr)
        {
            group[gr] = row.removeFromLeft(kw * count[gr]); row.removeFromLeft(gap);
            auto inner = group[gr].withTrimmedTop(14);
            for (int k = 0; k < count[gr]; ++k, ++n)
            {
                auto cell = inner.removeFromLeft(kw);
                labels[order[n] + 6].setBounds(cell.removeFromTop(16));
                knob[order[n]].setBounds(cell.reduced(4, 0));
            }
        }
        knob[1].getProperties().set("note", true);
        pats.vertical = true;
        pats.setBounds({});
        pats.resized();
        auto bottom = r.removeFromBottom(58).reduced(0, 10);
        mixer.setBounds(r.removeFromBottom(68).reduced(0, 3));
        hold.setBounds(bottom.removeFromLeft(140));
        bottom.removeFromLeft(8); sens.setBounds(bottom.removeFromLeft(120));
        for (auto* b : { &exp, &imp, &midiOut, &midiIn, &clear, &oneBar }) { b->setBounds(bottom.removeFromRight(112)); bottom.removeFromRight(6); }
        labels[5].setVisible(false);   // filter removed
        showViews();
        updateControls();
        const int sec = a.get("section");
        const bool gtrOn = sec == 1 || sec == P_CHORD || sec == P_BASS;
        for (auto& b : bars) b.setVisible(gtrOn);
        if (gtrOn)
        {
            auto slots = r.removeFromTop(44).reduced(8, 3);
            const int bw = slots.getWidth() / BARS;
            for (auto& b : bars) b.setBounds(slots.removeFromLeft(bw));
        }
        roll.setBounds(r.reduced(8, 14));
        for (auto* c : std::initializer_list<Component*> { &arpView, &chordView, &bassView, &loopView }) c->setBounds(roll.getBounds());
    }
    void showViews()
    {
        const int sec = a.get("section");
        arpView.setVisible(sec == P_ARP); roll.setVisible(sec == P_GTR || sec == P_DRUM);
        chordView.setVisible(sec == P_CHORD); bassView.setVisible(sec == P_BASS); loopView.setVisible(sec == P_LOOP);
        midiOut.setEnabled(sec != P_LOOP);
    }
};

AudioProcessorEditor* Arp::createEditor() { return new Editor(*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Arp(); }
