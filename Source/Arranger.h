// Arranger: FX pads, intro, variations, fills, ending, transport; SHIFT and MAP are placed by the editor
struct Arranger : Component, Timer
{
    Arp& a;
    TextButton shift { "SHIFT" }, start { "START" }, stop { "STOP" }, map { "MAP" }, sc[Arp::SCENES], pad[4],
               sampleBtn { "SAMPLES" }, presetBtn { "PRESETS" };
    bool mapping = false;
    std::function<void()> onChange, onSamples, onPresets;
    int shown = -1, ticks = 0;
    Arranger(Arp& p) : a(p)
    {
        for (auto* b : { &start, &stop, &sampleBtn, &presetBtn }) addAndMakeVisible(b);
        for (int i = 0; i < Arp::SCENES; ++i) { addAndMakeVisible(sc[i]); sc[i].onClick = [this, i] { click(i); }; }
        for (int i = 0; i < 4; ++i)
        {
            addAndMakeVisible(pad[i]);
            pad[i].onClick = [this, i]
            {
                if (!mapping && a.samples.slot[SampleBank::FIRST_PAD + i].path.isEmpty()) { if (onSamples) onSamples(); }
                else click(Arp::T_PAD + i);
            };
        }
        shift.onClick = [this] { click(Arp::T_SHIFT); };
        start.onClick = [this] { click(Arp::T_START); };
        stop.onClick = [this] { click(Arp::T_STOP); };
        map.onClick = [this] { mapping = !mapping; a.learn = -1; timerCallback(); };
        sampleBtn.onClick = [this] { if (onSamples) onSamples(); };
        presetBtn.onClick = [this] { if (onPresets) onPresets(); };
        startTimerHz(15); timerCallback();
    }
    void click(int target)
    {
        if (!mapping) a.perform(target);
        else if (a.learn.load() == target)   // second click: remove the mapping
        { a.midiMap[target] = -1; a.keyMap[target] = 0; a.learn = -1; a.mapDirty = true; }
        else
        {
            a.learn = target;
            if (auto* editor = shift.getParentComponent()) editor->grabKeyboardFocus();
        }
        timerCallback();
    }
    Button& button(int t)
    {
        if (t < Arp::SCENES) return sc[t];
        if (t >= Arp::T_PAD) return pad[t - Arp::T_PAD];
        return t == Arp::T_SHIFT ? shift : t == Arp::T_START ? start : stop;
    }
    String mapped(int target) const
    {
        String text;
        const int m = a.midiMap[target].load(), k = a.keyMap[target].load();
        if (m >= 128) text = "CC" + String(m - 128);
        else if (m >= 0) text = MidiMessage::getMidiNoteName(m, true, true, 3);
        if (k != 0) text << (text.isEmpty() ? "" : " / ") << KeyPress(k).getTextDescription().toUpperCase();
        return text;
    }
    void timerCallback() override
    {
        if (++ticks % 8 == 0) a.refreshUsed();
        map.setToggleState(mapping, dontSendNotification);
        const char* names[] = { "INTRO", "VAR 1", "VAR 2", "VAR 3", "VAR 4", "FILL 1", "FILL 2", "FILL 3", "FILL 4", "ENDING",
                                "SHIFT", "START", "STOP", "PAD 1", "PAD 2", "PAD 3", "PAD 4" };
        for (int i = 0; i < Arp::TARGETS; ++i)
        {
            String t = names[i];
            if (mapping) t << (a.learn.load() == i ? String(" ...") : mapped(i).isEmpty() ? String() : "=" + mapped(i));
            button(i).setButtonText(t);
        }
        shift.setToggleState(a.shift.load(), dontSendNotification);
        start.setToggleState(a.run.load(), dontSendNotification);
        for (int i = 0; i < 4; ++i) pad[i].setToggleState(a.samples.slot[SampleBank::FIRST_PAD + i].playing.load(), dontSendNotification);
        const int now = a.scene.load(), next = a.queued.load();
        for (int i = 0; i < Arp::SCENES; ++i)   // lit = current, blinking = waiting for the bar line
            sc[i].setToggleState(i == now || (i == next && ticks % 4 < 2), dontSendNotification);
        if (now != shown) { shown = now; if (onChange) onChange(); }
        repaint();
    }
    void resized() override
    {
        auto r = getLocalBounds();
        const int w = getWidth() / 6, h = getHeight() / 3;
        auto place = [w, h](int col, int row, Component& c) { c.setBounds(col * w + 3, row * h + 1, w - 6, h - 3); };
        place(0, 0, sampleBtn); place(5, 0, presetBtn);
        for (int i = 0; i < 4; ++i) place(i + 1, 0, pad[i]);
        place(0, 1, sc[Arp::S_INTRO]); place(5, 1, sc[Arp::S_END]);
        for (int i = 0; i < 4; ++i) { place(i + 1, 1, sc[Arp::S_VAR1 + i]); place(i + 1, 2, sc[Arp::S_FILL1 + i]); }
        place(0, 2, start); place(5, 2, stop);
    }
    void paintOverChildren(Graphics& g) override   // dot = this scene has notes
    {
        g.setColour(noteCol);
        for (int i = 0; i < Arp::SCENES && !mapping; ++i)
            if (a.sceneUsed[i].load()) g.fillEllipse((float) sc[i].getX() + 8, (float) sc[i].getBounds().getCentreY() - 2.5f, 5.0f, 5.0f);
    }
};
