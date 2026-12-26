// Full-page mixer
struct MixerPage : Component, Timer
{
    static constexpr int COLS = PARTS + 3, REV = PARTS, DLY = PARTS + 1, MST = PARTS + 2;
    Arp& a;
    TextButton back { "Back" }, m[PARTS], s[PARTS];
    OwnedArray<Slider> dials;
    struct Item { Slider* s; std::atomic<int>* v; String name; int column = 99; };
    std::vector<Item> items;
    Slider* fader[COLS];
    ComboBox time;
    std::function<void()> onBack;

    Slider* dial(std::atomic<int>& v, const String& name, int lo, int hi, int def, bool vertical = false)
    {
        auto* d = dials.add(new Slider());
        d->setSliderStyle(vertical ? Slider::LinearVertical : Slider::RotaryHorizontalVerticalDrag);
        d->setTextBoxStyle(Slider::NoTextBox, false, 0, 0);
        d->setRange(lo, hi, 1); d->setDoubleClickReturnValue(true, def);
        d->setValue(v.load(), dontSendNotification);
        d->onValueChange = [d, &v] { v = (int) d->getValue(); };
        d->setPopupDisplayEnabled(true, true, this);
        addAndMakeVisible(d); items.push_back({ d, &v, name });
        return d;
    }
    void panDial(std::atomic<int>& v)   // left - right
    {
        auto* d = dial(v, "PAN", -100, 100, 0);
        d->setSliderStyle(Slider::LinearHorizontal);
        d->textFromValueFunction = [](double x) { return x < -0.5 ? "L " + String(roundToInt(-x)) : x > 0.5 ? "R " + String(roundToInt(x)) : String("C"); };
    }
    MixerPage(Arp& p) : a(p)
    {
        const char* names[] = { "LOW", "MID", "HIGH", "DRIVE", "COMP", "PAN", "REVERB", "DELAY" };
        const int lo[] = { -12, -12, -12, 0, 0, -100, 0, 0 }, hi[] = { 12, 12, 12, 100, 100, 100, 100, 100 };
        for (int c = 0; c < PARTS; ++c)
        {
            for (int k = 0; k < KNOBS; ++k) if (k != K_PAN) dial(a.desk.knob[c][k], names[k], lo[k], hi[k], 0);
            panDial(a.desk.knob[c][K_PAN]);
            fader[c] = dial(a.pVol[c], {}, 0, 100, 80, true);
            for (auto& it : items) if (it.column == 99) it.column = c;
            m[c].setButtonText("M"); s[c].setButtonText("S");
            addAndMakeVisible(m[c]); addAndMakeVisible(s[c]);
            m[c].onClick = [this, c] { a.pMute[c] = !a.pMute[c].load(); };
            s[c].onClick = [this, c] { a.pSolo[c] = !a.pSolo[c].load(); };
        }
        dial(a.desk.revSize, "SIZE", 0, 100, 55); dial(a.desk.revDamp, "DAMP", 0, 100, 50); panDial(a.desk.revPan);
        fader[REV] = dial(a.desk.revLevel, {}, 0, 100, 80, true);
        dial(a.desk.dlyFeed, "FEEDBACK", 0, 90, 35); panDial(a.desk.dlyPan);
        fader[DLY] = dial(a.desk.dlyLevel, {}, 0, 100, 80, true);
        for (int k = 0; k < 5; ++k) dial(a.desk.knob[PARTS][k], names[k], lo[k], hi[k], 0);
        dial(a.desk.ceiling, "CEILING dB", -12, 0, 0); panDial(a.desk.mstPan);
        fader[MST] = dial(a.desk.masterVol, {}, 0, 100, 80, true);
        time.addItemList(delayTimes, 1); addAndMakeVisible(time);
        time.onChange = [this] { a.desk.dlyTime = time.getSelectedItemIndex(); };
        addAndMakeVisible(back); back.onClick = [this] { if (onBack) onBack(); };
        startTimerHz(30);
    }
    void timerCallback() override
    {
        if (!isVisible()) return;
        for (auto& it : items) if (!it.s->isMouseButtonDown()) it.s->setValue(it.v->load(), dontSendNotification);
        for (int c = 0; c < PARTS; ++c)
        { m[c].setToggleState(a.pMute[c].load(), dontSendNotification); s[c].setToggleState(a.pSolo[c].load(), dontSendNotification); }
        time.setSelectedItemIndex(a.desk.dlyTime.load(), dontSendNotification);
        repaint();
    }
    Rectangle<int> column(int c) const
    {
        auto r = getLocalBounds().reduced(8).withTrimmedTop(36);
        const int w = r.getWidth() / COLS;
        return { r.getX() + c * w, r.getY(), w - 6, r.getHeight() };
    }
    void resized() override
    {
        back.setBounds(8, 6, 110, 28);
        size_t i = 0;
        auto place = [&](Rectangle<int> area, int count)   // knobs in two columns, 74 px per row
        {
            for (int k = 0; k < count; ++k)
                items[i++].s->setBounds(area.getX() + (k % 2) * area.getWidth() / 2, area.getY() + (k / 2) * 74 + 14, area.getWidth() / 2, 56);
        };
        auto body = [&](int c) { return column(c).withTrimmedTop(62); };
        auto pan = [&](int c) { items[i++].s->setBounds(column(c).withTrimmedTop(62 + 4 * 74 + 14).withHeight(24).reduced(14, 0)); };
        auto slide = [&](int c) { items[i++].s->setBounds(column(c).withTrimmedTop(62 + 4 * 74 + 52).withTrimmedBottom(14).withTrimmedRight(30)); };
        for (int c = 0; c < PARTS; ++c)
        {
            place(body(c), KNOBS - 1); pan(c); slide(c);
            auto row = column(c).withTrimmedTop(30).withHeight(26).reduced(14, 0);
            m[c].setBounds(row.removeFromLeft(row.getWidth() / 2).reduced(3, 0)); s[c].setBounds(row.reduced(3, 0));
        }
        place(body(REV), 2); pan(REV); slide(REV);
        place(body(DLY).withTrimmedTop(74), 1); pan(DLY); slide(DLY);
        time.setBounds(column(DLY).withTrimmedTop(72).withHeight(28).reduced(12, 0));
        place(body(MST), 6); pan(MST); slide(MST);
    }
    void paint(Graphics& g) override
    {
        g.fillAll(bg);
        g.setColour(noteCol); g.setFont(displayFont(22.0f)); g.drawText("MIXER", 130, 6, 200, 28, Justification::centredLeft);
        for (int c = 0; c < COLS; ++c)
        {
            const auto r = column(c);
            g.setColour(panel); g.fillRoundedRectangle(r.toFloat(), 8.0f);
            g.setColour(c >= PARTS ? noteCol.withAlpha(0.6f) : Colours::white.withAlpha(0.13f)); g.drawRoundedRectangle(r.toFloat(), 8.0f, 1.0f);
            g.setColour(c < PARTS ? Colour(partHue[c]) : text); g.setFont(uiFont(13.0f, true));
            g.drawText(c == P_LOOP ? String("LOOP + FX") : c < PARTS ? String(partName[c]) : c == REV ? "REVERB" : c == DLY ? "DELAY" : "MASTER", r.withHeight(28), Justification::centred);
            const int meterIndex = c < PARTS ? c : c == REV ? PARTS + 1 : c == DLY ? PARTS + 2 : PARTS;
            const auto bar = r.withTrimmedTop(62 + 4 * 74 + 56).withTrimmedBottom(20).withLeft(r.getRight() - 24).withWidth(8).toFloat();
            g.setColour(Colours::black.withAlpha(0.5f)); g.fillRect(bar);
            const float db = Decibels::gainToDecibels(a.desk.meter[meterIndex].load(), -60.0f);
            g.setColour(db > -1.0f ? Colour(0xffd9534f) : noteCol);
            g.fillRect(bar.withTop(bar.getBottom() - bar.getHeight() * jlimit(0.0f, 1.0f, (db + 60.0f) / 60.0f)));
        }
        g.setColour(dim); g.setFont(uiFont(10.0f, true));
        for (auto& it : items) if (it.name.isNotEmpty())
        {
            g.drawText(it.name, it.s->getX(), it.s->getY() - 14, it.s->getWidth(), 14, Justification::centred);
            if (it.name == "PAN")
            {
                g.drawText("L", it.s->getX() - 10, it.s->getY(), 10, it.s->getHeight(), Justification::centred);
                g.drawText("R", it.s->getRight(), it.s->getY(), 10, it.s->getHeight(), Justification::centred);
            }
        }
    }
};
