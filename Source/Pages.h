// Full pages: samples, and the preset library
struct SamplePage : Component, Timer
{
    Arp& a;
    TextButton back { "Back" }, load[SampleBank::SLOTS], remove[SampleBank::SLOTS], play[SampleBank::SLOTS];
    ComboBox mode[SampleBank::SLOTS];
    Slider vol[SampleBank::SLOTS];
    std::unique_ptr<FileChooser> chooser;
    std::function<void()> onBack;
    String error;
    SamplePage(Arp& p) : a(p)
    {
        addAndMakeVisible(back); back.onClick = [this] { if (onBack) onBack(); };
        for (int i = 0; i < SampleBank::SLOTS; ++i)
        {
            load[i].setButtonText("Load"); remove[i].setButtonText("Clear"); play[i].setButtonText("Play / Stop");
            mode[i].addItemList({ "Once", "Twice", "Repeat" }, 1);
            vol[i].setSliderStyle(Slider::LinearHorizontal); vol[i].setTextBoxStyle(Slider::NoTextBox, false, 0, 0); vol[i].setRange(0, 100, 1);
            for (Component* c : std::initializer_list<Component*> { &load[i], &remove[i], &play[i], &mode[i], &vol[i] }) addAndMakeVisible(c);
            mode[i].onChange = [this, i] { a.samples.slot[i].mode = mode[i].getSelectedItemIndex(); };
            vol[i].onValueChange = [this, i] { a.samples.slot[i].volume = (int) vol[i].getValue(); };
            remove[i].onClick = [this, i] { a.samples.clear(i); };
            play[i].onClick = [this, i] { auto& s = a.samples.slot[i]; s.command = s.playing.load() ? 2 : 1; };
            load[i].onClick = [this, i]
            {
                chooser = std::make_unique<FileChooser>("Sample for " + SampleBank::name(i), File(), "*.wav;*.mp3");
                chooser->launchAsync(FileBrowserComponent::openMode | FileBrowserComponent::canSelectFiles, [this, i](const FileChooser& fc)
                {
                    if (fc.getResult() == File()) return;
                    error = a.samples.load(i, fc.getResult()) ? String() : String("Could not read that file (WAV or MP3, up to 60 seconds).");
                });
            };
        }
        startTimerHz(10);
    }
    void timerCallback() override
    {
        if (!isVisible()) return;
        for (int i = 0; i < SampleBank::SLOTS; ++i)
        {
            auto& s = a.samples.slot[i];
            mode[i].setSelectedItemIndex(s.mode.load(), dontSendNotification);
            if (!vol[i].isMouseButtonDown()) vol[i].setValue(s.volume.load(), dontSendNotification);
            play[i].setToggleState(s.playing.load(), dontSendNotification);
        }
        repaint();
    }
    Rectangle<int> line(int i) const { return { 24, 70 + i * 58, getWidth() - 48, 50 }; }
    void resized() override
    {
        back.setBounds(8, 6, 110, 28);
        for (int i = 0; i < SampleBank::SLOTS; ++i)
        {
            auto r = line(i).reduced(10, 10);
            vol[i].setBounds(r.removeFromRight(200)); r.removeFromRight(12);
            mode[i].setBounds(r.removeFromRight(130)); r.removeFromRight(12);
            play[i].setBounds(r.removeFromRight(110)); r.removeFromRight(8);
            remove[i].setBounds(r.removeFromRight(80)); r.removeFromRight(8);
            load[i].setBounds(r.removeFromRight(80));
        }
    }
    void paint(Graphics& g) override
    {
        g.fillAll(bg);
        g.setColour(noteCol); g.setFont(displayFont(22.0f)); g.drawText("SAMPLES", 130, 6, 200, 28, Justification::centredLeft);
        g.setColour(dim); g.setFont(uiFont(12.0f));
        g.drawText(error.isNotEmpty() ? error : String("Once / Twice / Repeat also sets how many times an intro, fill or ending plays."),
                   24, 40, getWidth() - 48, 24, Justification::centredLeft);
        for (int i = 0; i < SampleBank::SLOTS; ++i)
        {
            const auto r = line(i);
            g.setColour(panel); g.fillRoundedRectangle(r.toFloat(), 6.0f);
            g.setColour(text); g.setFont(uiFont(13.0f, true)); g.drawText(SampleBank::name(i), r.getX() + 14, r.getY(), 90, r.getHeight(), Justification::centredLeft);
            g.setFont(uiFont(13.0f));
            const auto& path = a.samples.slot[i].path;
            g.drawText(path.isEmpty() ? String("- no sample -") : File(path).getFileName(), r.getX() + 110, r.getY(), r.getWidth() - 760, r.getHeight(), Justification::centredLeft);
        }
    }
};

struct PresetPage : Component, ListBoxModel
{
    Arp& a;
    TextButton back { "Back" }, save { "Save" }, open { "Load" }, remove { "Delete" }, import { "Import file..." };
    TextEditor name;
    ListBox list;
    Array<File> files;
    std::function<void()> onBack, onImport;
    String message;
    bool confirm = false;
    static File folder()
    {
        auto d = File::getSpecialLocation(File::userDocumentsDirectory).getChildFile("SAHRA ARP/Presets");
        d.createDirectory();
        return d;
    }
    PresetPage(Arp& p) : a(p)
    {
        for (Component* c : std::initializer_list<Component*> { &back, &save, &open, &remove, &import, &name, &list }) addAndMakeVisible(c);
        list.setModel(this); list.setRowHeight(34);
        name.setTextToShowWhenEmpty("Preset name", Colours::grey);
        back.onClick = [this] { if (onBack) onBack(); };
        import.onClick = [this] { if (onImport) onImport(); };
        save.onClick = [this]
        {
            const auto n = File::createLegalFileName(name.getText().trim());
            if (n.isEmpty()) { message = "Type a name first."; repaint(); return; }
            const auto f = folder().getChildFile(n + ".sahra");
            if (f.existsAsFile() && !confirm) { confirm = true; message = "That name exists: press Save again to replace it."; repaint(); return; }
            MemoryBlock data; a.getStateInformation(data);
            message = f.replaceWithData(data.getData(), data.getSize()) ? "Saved " + n : String("Could not save.");
            confirm = false; refresh();
        };
        name.onTextChange = [this] { confirm = false; };
        open.onClick = [this] { load(list.getSelectedRow()); };
        remove.onClick = [this]
        {
            const int row = list.getSelectedRow();
            if (!isPositiveAndBelow(row, files.size())) return;
            if (remove.getButtonText() == "Delete") { remove.setButtonText("Sure?"); return; }
            files[row].moveToTrash(); refresh();
        };
    }
    void refresh()
    {
        files = folder().findChildFiles(File::findFiles, false, "*.sahra");
        files.sort();
        remove.setButtonText("Delete"); list.deselectAllRows(); list.updateContent(); repaint();
    }
    void load(int row)
    {
        if (!isPositiveAndBelow(row, files.size())) return;
        MemoryBlock data;
        if (files[row].loadFileAsData(data)) { a.setStateInformation(data.getData(), (int) data.getSize()); message = "Loaded " + files[row].getFileNameWithoutExtension(); }
        else message = "Could not read that preset.";
        repaint();
    }
    int getNumRows() override { return files.size(); }
    void listBoxItemClicked(int row, const MouseEvent&) override { name.setText(files[row].getFileNameWithoutExtension(), false); confirm = false; remove.setButtonText("Delete"); }
    void listBoxItemDoubleClicked(int row, const MouseEvent&) override { load(row); }
    void paintListBoxItem(int row, Graphics& g, int w, int h, bool selected) override
    {
        if (!isPositiveAndBelow(row, files.size())) return;
        g.setColour(selected ? noteCol.withAlpha(0.25f) : panel); g.fillRoundedRectangle(2.0f, 2.0f, w - 4.0f, h - 4.0f, 5.0f);
        g.setColour(text); g.setFont(uiFont(14.0f)); g.drawText(files[row].getFileNameWithoutExtension(), 14, 0, w - 28, h, Justification::centredLeft);
    }
    void resized() override
    {
        back.setBounds(8, 6, 110, 28);
        auto r = getLocalBounds().reduced(24).withTrimmedTop(24);
        auto top = r.removeFromTop(32);
        name.setBounds(top.removeFromLeft(320)); top.removeFromLeft(8); save.setBounds(top.removeFromLeft(100));
        import.setBounds(top.removeFromRight(140));
        r.removeFromTop(34);
        auto bottom = r.removeFromBottom(32);
        open.setBounds(bottom.removeFromLeft(120)); bottom.removeFromLeft(8); remove.setBounds(bottom.removeFromLeft(120));
        r.removeFromBottom(10); list.setBounds(r);
    }
    void paint(Graphics& g) override
    {
        g.fillAll(bg);
        g.setColour(noteCol); g.setFont(displayFont(22.0f)); g.drawText("PRESETS", 130, 6, 200, 28, Justification::centredLeft);
        g.setColour(dim); g.setFont(uiFont(13.0f)); g.drawText(message, 24, 84, getWidth() - 48, 26, Justification::centredLeft);
    }
};
