// Views for the chord, bass and loop sections, and the mixer strip
struct ChordView : Component, Timer
{
    Arp& a; TextButton mode[5];
    ChordView(Arp& p) : a(p)
    {
        const char* n[] = { "Pad", "Strum: quarters", "Strum: eighths", "Strum: pop", "Off" };
        for (int i = 0; i < 5; ++i)
        {
            mode[i].setButtonText(n[i]); addAndMakeVisible(mode[i]);
            mode[i].onClick = [this, i] { a.chordMode = i; };
        }
        startTimerHz(10);
    }
    void timerCallback() override
    {
        if (!isVisible()) return;
        for (int i = 0; i < 5; ++i) mode[i].setToggleState(a.chordMode.load() == i, dontSendNotification);
        repaint();
    }
    void resized() override
    {
        auto r = getLocalBounds().reduced(20).removeFromTop(36);
        for (auto& b : mode) b.setBounds(r.removeFromLeft(150).reduced(4, 0));
    }
    void paint(Graphics& g) override
    {
        g.fillAll(panel);
        const int id = a.shownChord.load() - 1;
        g.setColour(noteCol); g.setFont(displayFont(56.0f));
        g.drawText(id < 0 ? String("-") : roots[id / 6] + quals[id % 6], getLocalBounds(), Justification::centred);
        g.setColour(dim); g.setFont(uiFont(13.0f));
        g.drawText("Hold a chord or a slot key (C1 to D#2). Press M on CHORD in the mixer to hear it.",
                   getLocalBounds().removeFromBottom(40), Justification::centred);
    }
};

struct BassView : Component, Timer
{
    Arp& a; TextButton follow { "Follow chord" };
    static constexpr int TOP = 30, LEFT = 46, NROWS = 24;
    int from = 0, row = 0; bool erase = false;
    BassView(Arp& p) : a(p) { addAndMakeVisible(follow); follow.onClick = [this] { a.bassFollow = !a.bassFollow.load(); }; startTimerHz(30); }
    void timerCallback() override { if (isVisible()) { follow.setToggleState(a.bassFollow.load(), dontSendNotification); repaint(); } }
    void resized() override { follow.setBounds(LEFT, 3, 130, TOP - 6); }
    float cw() const { return (getWidth() - LEFT) / (float) a.get("length"); }
    float ch() const { return (getHeight() - TOP) / (float) NROWS; }
    void paint(Graphics& g) override
    {
        g.fillAll(bg);
        const int n = a.get("length"), now = a.playStep.load();
        for (int r = 0; r < NROWS; ++r)
        {
            const float y = TOP + (NROWS - 1 - r) * ch();
            g.setColour(String("010100101010")[r % 12] == '1' ? panel.darker(0.5f) : panel);
            g.fillRect((float) LEFT, y, (float) (getWidth() - LEFT), ch() - 1);
            g.setColour(text); g.setFont(uiFont(10.0f));
            g.drawText(roots[r % 12] + String(1 + r / 12), 0, (int) y, LEFT - 6, (int) ch(), Justification::centredRight);
        }
        for (int s = 0; s < n; ++s)
        {
            const float x = LEFT + s * cw();
            if (s == now) { g.setColour(accent.withAlpha(0.2f)); g.fillRect(x, (float) TOP, cw(), (float) (getHeight() - TOP)); }
            g.setColour(line); g.fillRect(x, (float) TOP, 1.0f, (float) (getHeight() - TOP));
            const int b = a.bass[s].load();
            if (b <= 0) continue;
            const bool tied = a.btie[s].load() != 0;
            g.setColour(Colour(partHue[P_BASS]));
            g.fillRoundedRectangle(x + (tied ? -2 : 2), TOP + (NROWS - b) * ch() + 1, cw() - (tied ? 0 : 4), ch() - 3, 2.0f);
        }
    }
    int stepAt(int x) const { return jlimit(0, a.get("length") - 1, (int) ((x - LEFT) / cw())); }
    void mouseDown(const MouseEvent& e) override
    {
        if (e.x < LEFT || e.y < TOP) { from = -1; return; }
        from = stepAt(e.x); row = jlimit(0, NROWS - 1, NROWS - 1 - (int) ((e.y - TOP) / ch()));
        erase = a.bass[from].load() == row + 1;
        put(from);
    }
    void mouseDrag(const MouseEvent& e) override   // drag to the right = long note
    {
        if (from >= 0) for (int s = from; s <= stepAt(e.x); ++s) put(s);
    }
    void put(int s)
    {
        if (erase) { if (a.bass[s].load() == row + 1) { a.bass[s] = 0; a.btie[s] = 0; if (s + 1 < STEPS) a.btie[s + 1] = 0; } return; }
        a.bass[s] = row + 1; a.btie[s] = s > from ? 1 : 0;
        if (s + 1 < STEPS) a.btie[s + 1] = 0;
    }
};

struct LoopView : Component, Timer
{
    Arp& a; TextButton load { "Import WAV / MP3" }, remove { "Remove" }; ComboBox beats;
    std::unique_ptr<FileChooser> chooser;
    String error;
    LoopView(Arp& p) : a(p)
    {
        addAndMakeVisible(load); addAndMakeVisible(remove); addAndMakeVisible(beats);
        for (int n : { 1, 2, 4, 8, 12, 16, 24, 32, 48, 64, 128 }) beats.addItem(String(n) + " beats", n);
        beats.onChange = [this] { if (beats.getSelectedId() > 0) a.curLoop().beats = beats.getSelectedId(); };
        remove.onClick = [this] { a.curLoop().clear(); repaint(); };
        load.onClick = [this]
        {
            chooser = std::make_unique<FileChooser>("Import loop", File(), "*.wav;*.mp3");
            chooser->launchAsync(FileBrowserComponent::openMode | FileBrowserComponent::canSelectFiles, [this](const FileChooser& fc)
            {
                const auto f = fc.getResult();
                if (f == File()) return;
                error = a.curLoop().load(f) ? String() : String("Could not read this file (WAV or MP3, up to 2 minutes).");
                repaint();
            });
        };
        startTimerHz(10);
    }
    void timerCallback() override
    {
        if (!isVisible()) return;
        const int n = a.curLoop().beats.load();
        if (beats.indexOfItemId(n) < 0) beats.addItem(String(n) + " beats", n);
        beats.setSelectedId(n, dontSendNotification);
        repaint();
    }
    void resized() override
    {
        auto r = getLocalBounds().reduced(16).removeFromTop(32);
        load.setBounds(r.removeFromLeft(170)); r.removeFromLeft(8);
        remove.setBounds(r.removeFromLeft(90)); r.removeFromLeft(8);
        beats.setBounds(r.removeFromLeft(130));
    }
    void paint(Graphics& g) override
    {
        g.fillAll(panel);
        auto area = getLocalBounds().reduced(16).withTrimmedTop(70);
        g.setColour(text); g.setFont(uiFont(13.0f));
        auto& loop = a.curLoop();
        const char* scenes[] = { "INTRO", "VAR 1", "VAR 2", "VAR 3", "VAR 4", "FILL 1", "FILL 2", "FILL 3", "FILL 4", "ENDING" };
        g.drawText("Loop of " + String(scenes[a.scene.load()]) + "  -  drag a WAV or MP3 file here",
                   getLocalBounds().reduced(16).withTrimmedTop(40).withHeight(22), Justification::centredLeft);
        const auto& b = loop.source;
        if (error.isNotEmpty() || b.getNumSamples() == 0)
        {
            g.drawText(error.isNotEmpty() ? error : loop.path.isNotEmpty() ? "File not found: " + loop.path : String("No loop loaded"),
                       area, Justification::centred);
            return;
        }
        const double original = loop.beats.load() * 60.0 * loop.sourceRate / b.getNumSamples();
        g.drawText(File(loop.path).getFileName() + "   |   loop " + String(original, 1) + " BPM  ->  project "
                   + String(a.bpmNow.load(), 1) + " BPM", area.removeFromTop(24), Justification::centredLeft);
        g.setColour(noteCol);
        const int w = area.getWidth(), per = jmax(1, b.getNumSamples() / jmax(1, w));
        for (int x = 0; x < w && x * per < b.getNumSamples(); ++x)
        {
            const float m = jmin(1.0f, b.getMagnitude(x * per, jmin(per, b.getNumSamples() - x * per)));
            g.fillRect((float) (area.getX() + x), area.getCentreY() - m * area.getHeight() * 0.45f, 1.0f, jmax(1.0f, m * area.getHeight() * 0.9f));
        }
    }
};

struct Mixer : Component, Timer
{
    Arp& a;
    TextButton name[PARTS], m[PARTS], s[PARTS], syn[PARTS];
    Slider vol[PARTS];
    std::function<void(int)> onSelect;
    Mixer(Arp& p) : a(p)
    {
        for (int i = 0; i < PARTS; ++i)
        {
            name[i].setButtonText(partName[i]); m[i].setButtonText("M"); s[i].setButtonText("S"); syn[i].setButtonText("SYN");
            for (auto* b : { &name[i], &m[i], &s[i], &syn[i] }) addAndMakeVisible(b);
            syn[i].setVisible(i != P_LOOP);
            syn[i].setTooltip("On: built-in sound. Off: hosted instrument / MIDI out.");
            name[i].onClick = [this, i] { if (onSelect) onSelect(i); };
            m[i].onClick = [this, i] { a.pMute[i] = !a.pMute[i].load(); };
            s[i].onClick = [this, i] { a.pSolo[i] = !a.pSolo[i].load(); };
            syn[i].onClick = [this, i] { a.pSynth[i] = !a.pSynth[i].load(); };
            vol[i].setSliderStyle(Slider::LinearHorizontal); vol[i].setTextBoxStyle(Slider::NoTextBox, false, 0, 0);
            vol[i].setRange(0, 100, 1); addAndMakeVisible(vol[i]);
            vol[i].onValueChange = [this, i] { a.pVol[i] = (int) vol[i].getValue(); };
        }
        startTimerHz(10); timerCallback();
    }
    void timerCallback() override
    {
        for (int i = 0; i < PARTS; ++i)
        {
            name[i].setToggleState(a.get("section") == i, dontSendNotification);
            m[i].setToggleState(a.pMute[i].load(), dontSendNotification);
            s[i].setToggleState(a.pSolo[i].load(), dontSendNotification);
            syn[i].setToggleState(a.pSynth[i].load(), dontSendNotification);
            if (!vol[i].isMouseButtonDown()) vol[i].setValue(a.pVol[i].load(), dontSendNotification);
        }
    }
    void resized() override
    {
        const int w = getWidth() / PARTS;
        for (int i = 0; i < PARTS; ++i)
        {
            Rectangle<int> c(i * w, 0, w - 6, getHeight());
            auto top = c.removeFromTop(30);
            syn[i].setBounds(top.removeFromRight(40)); s[i].setBounds(top.removeFromRight(28)); m[i].setBounds(top.removeFromRight(28));
            name[i].setBounds(top);
            vol[i].setBounds(c);
        }
    }
};
