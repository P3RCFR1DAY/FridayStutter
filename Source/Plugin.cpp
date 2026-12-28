#include <juce_audio_utils/juce_audio_utils.h>
using namespace juce;
using APVTS = AudioProcessorValueTreeState;

struct Knob { const char* id; const char* name; float lo, hi, def; };
static const Knob knobs[] = {
    {"accel","Speed Ramp",-2,2,0}, {"pitch","Pitch Ramp",-24,24,0}, {"decay","Decay",0,1,0},
    {"gate","Gate",0.1f,1,1}, {"filter","Filter",-1,1,0}, {"crush","Crush",0,1,0},
    {"pan","Ping Pong",0,1,0}, {"mix","Mix",0,1,1} };
static const StringArray rates {"1/4","1/6","1/8","1/12","1/16","1/24","1/32","1/64"};
static const float beats[] = {1, 2.f/3, 0.5f, 1.f/3, 0.25f, 1.f/6, 0.125f, 0.0625f};

static APVTS::ParameterLayout layout() {
    APVTS::ParameterLayout l;
    for (auto& k : knobs) l.add(std::make_unique<AudioParameterFloat>(ParameterID{k.id,1}, k.name, k.lo, k.hi, k.def));
    l.add(std::make_unique<AudioParameterInt>(ParameterID{"count",1}, "Stutters", 1, 64, 3));
    l.add(std::make_unique<AudioParameterBool>(ParameterID{"go",1}, "STUTTER", false));
    l.add(std::make_unique<AudioParameterChoice>(ParameterID{"rate",1}, "Size", rates, 4));
    l.add(std::make_unique<AudioParameterChoice>(ParameterID{"rev",1}, "Reverse", StringArray{"Forward","Reverse","Every Other"}, 0));
    l.add(std::make_unique<AudioParameterChoice>(ParameterID{"auto",1}, "Auto", StringArray{"Button only","Every 1 bar","Every 2 bars","Every 4 bars","Every 8 bars"}, 0));
    return l;
}

class FridayStutter : public AudioProcessor {
    AudioBuffer<float> cap; bool active = false, wasGo = false;
    int k = 0, total = 3, len = 1, period = 1, phase = 0, written = 0; long long lastBar = -1;
    double sr = 44100; float z[2] = {};
public:
    APVTS state{*this, nullptr, "state", layout()};
    std::atomic<int> current{-1};
    float get(const char* id) const { return state.getRawParameterValue(id)->load(); }
    FridayStutter() : AudioProcessor(BusesProperties().withInput("In", AudioChannelSet::stereo()).withOutput("Out", AudioChannelSet::stereo())) {}
    bool isBusesLayoutSupported(const BusesLayout& l) const override {
        return l.getMainInputChannelSet() == AudioChannelSet::stereo() && l.getMainOutputChannelSet() == AudioChannelSet::stereo();
    }
    void prepareToPlay(double s, int) override { sr = s; cap.setSize(2, (int)(s * 4)); cap.clear(); active = false; lastBar = -1; }
    void releaseResources() override {}
    void processBlock(AudioBuffer<float>& b, MidiBuffer&) override {
        ScopedNoDenormals nd;
        double bpm = 140, ppq = 0; bool playing = false;
        if (auto* ph = getPlayHead()) if (auto pos = ph->getPosition()) {
            if (auto x = pos->getBpm()) bpm = jmax(40.0, *x);
            if (auto x = pos->getPpqPosition()) ppq = *x;
            playing = pos->getIsPlaying();
        }
        bool go = get("go") > 0.5f; bool fire = go && !wasGo; wasGo = go;
        int every = (int)get("auto"), fireAt = fire ? 0 : -1;
        double step = bpm / 60.0 / sr, span = every > 0 ? 4.0 * (1 << (every - 1)) : 0;
        if (!playing) lastBar = -1;
        float accel = get("accel"), pitch = get("pitch"), decay = get("decay"), gate = get("gate"), filt = get("filter");
        float crush = get("crush"), pan = get("pan"), mix = get("mix"); int rev = (int)get("rev");
        for (int i = 0; i < b.getNumSamples(); ++i) {
            if (playing && span > 0) {
                long long bar = (long long)std::floor((ppq + i * step) / span + 1.0e-6);
                if (bar != lastBar) { lastBar = bar; fireAt = i; }
            }
            if (i == fireAt) {
                active = true; k = phase = written = 0; total = (int)get("count");
                len = jlimit(64, cap.getNumSamples() - 1, (int)(beats[(int)get("rate")] * 60.0 / bpm * sr));
                period = len;
            }
            if (!active) continue;
            float prog = total > 1 ? (float)k / (float)(total - 1) : 0.f;
            bool backwards = k > 0 && (rev == 1 || (rev == 2 && k % 2 == 1));
            float ratio = k > 0 ? std::pow(2.f, pitch * prog / 12.f) : 1.f;
            int fade = jmax(1, jmin((int)(sr * 0.002), period / 4));
            int on = (int)((float)period * gate);
            float env = phase < on ? jmin(1.f, (float)jmin(phase, on - phase) / (float)fade) : 0.f;
            env *= 1.f - decay * prog;
            float cut = filt < 0 ? 18000.f * std::pow(0.015f, -filt * prog) : 20.f * std::pow(200.f, filt * prog);
            float coef = 1.f - std::exp(-MathConstants<float>::twoPi * cut / (float)sr);
            for (int ch = 0; ch < 2; ++ch) {
                float in = b.getSample(ch, i), v = in;
                if (k == 0 && written < len) cap.setSample(ch, written, in);
                if (k > 0) {
                    double p = std::fmod((double)phase * ratio, (double)len);
                    if (backwards) p = len - 1 - p;
                    int a = (int)p, c = jmin(a + 1, len - 1); float f = (float)(p - a);
                    v = cap.getSample(ch, a) * (1 - f) + cap.getSample(ch, c) * f;
                }
                z[ch] += coef * (v - z[ch]);
                if (filt < 0) v = z[ch]; else if (filt > 0) v -= z[ch];
                if (crush > 0) { float q = std::pow(2.f, 12.f - 9.f * crush); v = std::round(v * q) / q; }
                v *= env;
                if (k % 2 != ch) v *= 1.f - pan;
                b.setSample(ch, i, in + (v - in) * mix);
            }
            if (k == 0) ++written;
            if (++phase >= period) {
                phase = 0;
                if (++k >= total) active = false;
                else period = jmax(64, (int)((float)len * std::pow(2.f, -accel * (float)k / (float)jmax(1, total - 1))));
            }
        }
        current.store(active ? k : -1);
    }
    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "FridayStutter"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const String getProgramName(int) override { return {}; }
    void changeProgramName(int, const String&) override {}
    void getStateInformation(MemoryBlock& d) override { if (auto x = state.copyState().createXml()) copyXmlToBinary(*x, d); }
    void setStateInformation(const void* d, int s) override { if (auto x = getXmlFromBinary(d, s)) state.replaceState(ValueTree::fromXml(*x)); }
};

static const Colour cyan(0xff5ff6ff), pink(0xffff5ad6), lime(0xffd9ff5a), navy(0xff0a0628);

struct StarLook : LookAndFeel_V4 {
    StarLook() {
        setColour(Slider::textBoxTextColourId, cyan); setColour(Slider::textBoxOutlineColourId, Colours::transparentBlack);
        setColour(ComboBox::textColourId, cyan); setColour(PopupMenu::backgroundColourId, navy);
        setColour(PopupMenu::highlightedBackgroundColourId, Colour(0xff5b2a9d));
    }
    void drawRotarySlider(Graphics& g, int x, int y, int w, int h, float pos, float a0, float a1, Slider&) override {
        auto c = Rectangle<int>(x, y, w, h).toFloat().getCentre();
        float r = (float)jmin(w, h) * 0.5f - 3, ang = a0 + pos * (a1 - a0), body = r - 8;
        Path track, arc;
        track.addCentredArc(c.x, c.y, r - 2, r - 2, 0, a0, a1, true);
        arc.addCentredArc(c.x, c.y, r - 2, r - 2, 0, a0, ang, true);
        g.setColour(Colour(0xff241a55)); g.strokePath(track, PathStrokeType(4));
        g.setColour(pink.withAlpha(0.22f)); g.strokePath(arc, PathStrokeType(10));
        g.setGradientFill(ColourGradient(cyan, c.x - r, c.y, pink, c.x + r, c.y, false)); g.strokePath(arc, PathStrokeType(4));
        g.setColour(Colours::black.withAlpha(0.6f)); g.fillEllipse(c.x - body, c.y - body + 3, body * 2, body * 2);
        g.setGradientFill(ColourGradient(Colour(0xfff4f0ff), c.x - body, c.y - body, Colour(0xff3a3266), c.x + body, c.y + body, false));
        g.fillEllipse(c.x - body, c.y - body, body * 2, body * 2);
        float face = body - 4;
        g.setGradientFill(ColourGradient(Colour(0xff4b3b8f), c.x, c.y - face, Colour(0xff0d0826), c.x, c.y + face, false));
        g.fillEllipse(c.x - face, c.y - face, face * 2, face * 2);
        auto tip = c.getPointOnCircumference(face - 5, ang);
        g.setColour(cyan.withAlpha(0.35f)); g.fillEllipse(tip.x - 6, tip.y - 6, 12, 12);
        g.setColour(Colours::white); g.drawLine({c.getPointOnCircumference(face * 0.35f, ang), tip}, 2.5f);
        g.fillEllipse(tip.x - 2.5f, tip.y - 2.5f, 5, 5);
    }
    void drawButtonBackground(Graphics& g, Button& b, const Colour&, bool over, bool down) override {
        auto r = b.getLocalBounds().toFloat().reduced(3);
        bool on = b.getToggleState() || down;
        auto glow = b.getButtonText() == "STUTTER" ? pink : cyan;
        float round = b.getButtonText() == "STUTTER" ? r.getHeight() * 0.5f : 7.f;
        g.setColour(glow.withAlpha(on ? 0.45f : over ? 0.28f : 0.12f)); g.fillRoundedRectangle(r.expanded(3), round + 3);
        g.setGradientFill(ColourGradient(on ? Colour(0xffff9be8) : Colour(0xff4a3a92), 0, r.getY(),
                                         on ? Colour(0xff8a1670) : Colour(0xff0f0930), 0, r.getBottom(), false));
        g.fillRoundedRectangle(r, round);
        g.setColour(Colours::white.withAlpha(0.18f)); g.fillRoundedRectangle(r.reduced(5, 3).withHeight(r.getHeight() * 0.35f), round * 0.6f);
        g.setColour(glow); g.drawRoundedRectangle(r, round, 1.5f);
    }
    void drawButtonText(Graphics& g, TextButton& b, bool, bool) override {
        g.setColour(Colours::white);
        g.setFont(FontOptions(b.getButtonText() == "STUTTER" ? 22.f : 15.f, Font::bold));
        g.drawText(b.getButtonText(), b.getLocalBounds(), Justification::centred);
    }
    void drawToggleButton(Graphics& g, ToggleButton& t, bool over, bool) override {
        auto r = t.getLocalBounds().toFloat();
        bool on = t.getToggleState();
        Rectangle<float> sw(r.getX() + 2, r.getCentreY() - 9, 36, 18);
        g.setColour(on ? Colour(0xff8a1670) : Colour(0xff1a1244)); g.fillRoundedRectangle(sw, 9);
        g.setColour(on ? pink : cyan.withAlpha(over ? 0.9f : 0.5f)); g.drawRoundedRectangle(sw, 9, 1.5f);
        g.setColour(on ? Colours::white : Colour(0xff8f86bd)); g.fillEllipse(on ? sw.getRight() - 16 : sw.getX() + 2, sw.getY() + 2, 14, 14);
        g.setColour(Colours::white); g.setFont(14.f);
        g.drawText(t.getButtonText(), r.withTrimmedLeft(44), Justification::centredLeft);
    }
    void drawComboBox(Graphics& g, int w, int h, bool, int, int, int, int, ComboBox&) override {
        g.setColour(Colour(0xff120b36)); g.fillRoundedRectangle(0, 0, (float)w, (float)h, 6);
        g.setColour(cyan.withAlpha(0.7f)); g.drawRoundedRectangle(0.75f, 0.75f, (float)w - 1.5f, (float)h - 1.5f, 6, 1.5f);
        Path a; a.addTriangle((float)w - 18, (float)h * 0.4f, (float)w - 8, (float)h * 0.4f, (float)w - 13, (float)h * 0.65f);
        g.setColour(pink); g.fillPath(a);
    }
};

static Font ui(float h, float spacing = 0.f) {
    return Font(FontOptions("Bahnschrift", h, Font::bold)).withExtraKerningFactor(spacing);
}
static void chromeText(Graphics& g, const String& text, float cy, float h, float spacing) {
    GlyphArrangement ga; ga.addLineOfText(ui(h, spacing).withHorizontalScale(1.15f), text, 0, 0);
    Path p; ga.createPath(p);
    auto b = p.getBounds();
    p.applyTransform(AffineTransform::shear(-0.18f, 0).translated(410 - b.getCentreX() + 0.18f * b.getCentreY(), cy - b.getCentreY()));
    b = p.getBounds();
    for (float w : { 12.f, 7.f, 3.f }) { g.setColour(pink.withAlpha(0.16f)); g.strokePath(p, PathStrokeType(w)); }
    ColourGradient c(Colours::white, 0, b.getY(), Colour(0xffff7be0), 0, b.getBottom(), false);
    c.addColour(0.48, cyan); c.addColour(0.52, Colour(0xff2a1670));
    g.setGradientFill(c); g.fillPath(p);
    g.setColour(Colours::white.withAlpha(0.8f)); g.strokePath(p, PathStrokeType(0.7f));
}

struct Preset { const char* name; int rate, count; float accel, pitch, decay, gate, filter, crush, pan; int rev; };
static const Preset presets[] = {
 {"Triple Tap",4,3,0,0,0,1,0,0,0,0}, {"Double Up",2,2,0,0,0,1,0,0,0,0}, {"Classic 1/8",2,4,0,0,0,0.9f,0,0,0,0},
 {"Machine Gun",6,16,0,0,0,0.7f,0,0,0,0}, {"Triplet Bounce",3,6,0,0,0.2f,0.8f,0,0,0,0}, {"Speed Up Riser",2,16,1.8f,12,0,1,0.6f,0,0,0},
 {"Slow Down",4,8,-1.5f,-5,0.2f,1,0,0,0,0}, {"Pitch Climb",4,8,0,12,0,0.9f,0,0,0,0}, {"Pitch Dive",4,8,0,-12,0.2f,1,0,0,0,0},
 {"Octave Jump",2,4,0,24,0,0.8f,0,0,0,0}, {"Fade Echo",2,6,0,0,0.85f,1,-0.4f,0,0,0}, {"Underwater",4,8,0,-3,0.2f,1,-1,0,0,0},
 {"Thin Out",4,8,0,0,0,1,1,0,0,0}, {"Rewind",2,3,0,0,0,1,0,0,0,1}, {"Back and Forth",4,8,0,0,0,1,0,0,0,2},
 {"Ping Pong",2,8,0,0,0.3f,0.8f,0,0,1,0}, {"Bit Crushed",4,8,0,0,0,0.9f,0,0.7f,0,0}, {"Robot Buzz",7,48,0,0,0,1,0,0.3f,0,0},
 {"Glitch Galaxy",5,18,0.8f,7,0,0.6f,0,0.5f,0.8f,2}, {"Black Hole",4,12,-2,-24,0.5f,1,-0.7f,0,0,0}, {"Lift Off",4,32,2,24,0,0.8f,0.8f,0,0,0},
 {"Choppy Gate",2,8,0,0,0,0.35f,0,0,0,0}, {"Drill Roll",5,12,0.6f,0,0,0.7f,0,0,0.3f,0}, {"Last Word",0,2,0,-2,0.3f,1,-0.3f,0,0,0} };

class Editor : public AudioProcessorEditor, private Timer {
    FridayStutter& proc; StarLook look; Image back; int tick = 0;
    OwnedArray<Slider> sliders; OwnedArray<Label> labels; OwnedArray<APVTS::SliderAttachment> sa;
    TextButton go{"STUTTER"}; ComboBox preset, rate, rev, every; Slider count; Label revLabel;
    std::unique_ptr<APVTS::SliderAttachment> countA;
    std::unique_ptr<APVTS::ComboBoxAttachment> rateA, revA, everyA;
    void set(const char* id, float v) {
        auto* p = proc.state.getParameter(id);
        p->beginChangeGesture(); p->setValueNotifyingHost(p->convertTo0to1(v)); p->endChangeGesture();
    }
    void load(const Preset& p) {
        const float v[] = {p.accel, p.pitch, p.decay, p.gate, p.filter, p.crush, p.pan, 1.f};
        for (int i = 0; i < 8; ++i) set(knobs[i].id, v[i]);
        set("rate", (float)p.rate); set("count", (float)p.count); set("rev", (float)p.rev);
    }
    void timerCallback() override { ++tick; repaint(0, 0, 820, 300); }
    void makeBack() {
        back = Image(Image::RGB, 1640, 1120, true); Graphics g(back); g.addTransform(AffineTransform::scale(2));
        g.setGradientFill(ColourGradient(Colour(0xff02010a), 0, 0, Colour(0xff1a0b45), 0, 560, false)); g.fillAll();
        auto cloud = [&](float x, float y, float r, Colour c) {
            g.setGradientFill(ColourGradient(c.withAlpha(0.28f), x, y, c.withAlpha(0.f), x + r, y, true));
            g.fillEllipse(x - r, y - r, r * 2, r * 2);
        };
        cloud(130, 120, 260, Colour(0xff7b2cff)); cloud(720, 250, 280, Colour(0xffff2fb3));
        cloud(410, 180, 190, Colour(0xff1fd8ff)); cloud(250, 540, 300, Colour(0xff2a4bff));
        Random r(11);
        for (int i = 0; i < 420; ++i) {
            float x = r.nextFloat() * 820, y = r.nextFloat() * 560, z = 0.4f + std::pow(r.nextFloat(), 4.f) * 2.2f;
            g.setColour(Colours::white.withAlpha(0.3f + r.nextFloat() * 0.6f)); g.fillEllipse(x, y, z, z);
        }
        g.setColour(pink.withAlpha(0.16f));
        for (int i = -10; i <= 10; ++i) g.drawLine(410 + i * 24.f, 440, 410 + i * 110.f, 560, 1);
        for (float y = 446; y < 560; y += (y - 438) * 0.35f) g.drawLine(0, y, 820, y, 1);
        g.setGradientFill(ColourGradient(Colour(0xffffb3ec), 726, 14, Colour(0xff2b0f66), 766, 58, false));
        g.fillEllipse(722, 14, 44, 44);
        Path ring; ring.addEllipse(704, 29, 80, 14);
        g.setColour(cyan.withAlpha(0.8f)); g.strokePath(ring, PathStrokeType(1.5f), AffineTransform::rotation(-0.3f, 744, 36));
        g.setColour(Colour(0xff8f86bd)); g.drawRoundedRectangle(5, 5, 810, 550, 14, 2);
        g.setColour(Colours::white.withAlpha(0.25f)); g.drawRoundedRectangle(9, 9, 802, 542, 11, 1);
        const char* titles[] = { "MOVEMENT", "TEXTURE" };
        for (int i = 0; i < 2; ++i) {
            float y = 334.f + 112.f * (float)i;
            g.setGradientFill(ColourGradient(Colour(0xcc231663), 0, y, Colour(0xcc090420), 0, y + 108, false));
            g.fillRoundedRectangle(24, y, 772, 108, 14);
            g.setGradientFill(ColourGradient(cyan.withAlpha(0.8f), 24, y, pink.withAlpha(0.8f), 796, y, false));
            g.drawRoundedRectangle(24, y, 772, 108, 14, 1.3f);
            g.setColour(Colour(0xff12092f)); g.fillRoundedRectangle(40, y - 7, 112, 14, 7);
            g.setColour(cyan); g.setFont(ui(10.f, 0.15f)); g.drawText(titles[i], 40, (int)y - 7, 112, 14, Justification::centred);
        }
    }
public:
    Editor(FridayStutter& p) : AudioProcessorEditor(p), proc(p) {
        auto& s = p.state; setLookAndFeel(&look); look.setDefaultSansSerifTypefaceName("Bahnschrift"); makeBack();
        for (auto& k : knobs) {
            auto* sl = sliders.add(new Slider(Slider::RotaryHorizontalVerticalDrag, Slider::TextBoxBelow));
            auto* lb = labels.add(new Label({}, String(k.name).toUpperCase())); lb->setJustificationType(Justification::centred);
            lb->setFont(ui(13.f, 0.12f)); addAndMakeVisible(sl); addAndMakeVisible(lb);
            sa.add(new APVTS::SliderAttachment(s, k.id, *sl)); sl->setNumDecimalPlacesToDisplay(2); sl->updateText();
        }
        count.setSliderStyle(Slider::IncDecButtons); count.setTextBoxStyle(Slider::TextBoxLeft, false, 70, 34);
        countA = std::make_unique<APVTS::SliderAttachment>(s, "count", count);
        rate.addItemList(rates, 1); rev.addItemList(s.getParameter("rev")->getAllValueStrings(), 1);
        every.addItemList(s.getParameter("auto")->getAllValueStrings(), 1);
        rateA = std::make_unique<APVTS::ComboBoxAttachment>(s, "rate", rate);
        revA = std::make_unique<APVTS::ComboBoxAttachment>(s, "rev", rev);
        everyA = std::make_unique<APVTS::ComboBoxAttachment>(s, "auto", every);
        int n = 1; for (auto& pr : presets) preset.addItem(pr.name, n++);
        preset.setTextWhenNothingSelected("Choose a preset");
        preset.onChange = [this] { int i = preset.getSelectedItemIndex(); if (i >= 0) load(presets[i]); };
        revLabel.setText("DIRECTION", dontSendNotification); revLabel.setFont(ui(13.f, 0.12f)); revLabel.setJustificationType(Justification::centred);
        go.onStateChange = [this] { bool d = go.isDown(); if (d != (proc.get("go") > 0.5f)) set("go", d ? 1.f : 0.f); };
        for (auto* c : std::initializer_list<Component*>{&go,&preset,&rate,&rev,&every,&count,&revLabel}) addAndMakeVisible(c);
        setSize(820, 560); startTimerHz(30);
    }
    ~Editor() override { stopTimer(); setLookAndFeel(nullptr); }
    void paint(Graphics& g) override {
        g.drawImage(back, Rectangle<float>(0, 0, 820, 560));
        for (int i = 0; i < 14; ++i) {
            float x = 30.f + (float)((i * 173) % 760), y = 20.f + (float)((i * 97) % 270);
            float a = 0.5f + 0.5f * std::sin((float)tick * 0.08f + (float)i), l = 2 + 4 * a;
            g.setColour(Colours::white.withAlpha(0.15f + 0.7f * a));
            g.drawLine(x - l, y, x + l, y, 1); g.drawLine(x, y - l, x, y + l, 1);
        }
        chromeText(g, "FRIDAYSTUTTER", 31, 40, 0.06f);
        g.setColour(lime); g.setFont(ui(11.f, 0.45f)); g.drawText("BY PERCFRIDAY", 0, 52, 820, 14, Justification::centred);
        g.setFont(ui(11.f, 0.2f));
        g.drawText("PRESET", 40, 74, 280, 14, Justification::left); g.drawText("SIZE", 340, 74, 120, 14, Justification::left);
        g.drawText("AUTO", 480, 74, 140, 14, Justification::left); g.drawText("STUTTERS (TYPE IT)", 640, 74, 150, 14, Justification::left);
        Rectangle<float> screen(40, 134, 600, 160);
        g.setColour(Colour(0xcc0b0628)); g.fillRoundedRectangle(screen, 10);
        g.setColour(cyan); g.drawRoundedRectangle(screen, 10, 1.3f);
        int n = (int)proc.get("count"), cur = proc.current.load();
        float accel = proc.get("accel"), decay = proc.get("decay"), gate = proc.get("gate"), sum = 0;
        auto size = [&](int i) { return std::pow(2.f, -accel * (float)i / (float)jmax(1, n - 1)); };
        for (int i = 0; i < n; ++i) sum += size(i);
        float x = 52;
        for (int i = 0; i < n; ++i) {
            float w = 576 * size(i) / sum, h = 125 * (1 - 0.9f * decay * (float)i / (float)jmax(1, n - 1));
            auto c = cyan.interpolatedWith(pink, (float)i / (float)jmax(1, n - 1));
            g.setColour(i == cur ? Colours::white : c.withAlpha(0.8f));
            g.fillRoundedRectangle(x + 1, 280 - h, jmax(1.5f, w * gate - 2), h, 3);
            x += w;
        }
    }
    void resized() override {
        preset.setBounds(40, 90, 280, 30); rate.setBounds(340, 90, 120, 30); every.setBounds(480, 90, 140, 30);
        count.setBounds(640, 88, 150, 34); go.setBounds(660, 160, 130, 110);
        for (int i = 0; i < sliders.size(); ++i) {
            int x = (i < 5 ? 35 + i * 150 : 110 + (i - 5) * 150), y = i < 5 ? 340 : 450;
            labels[i]->setBounds(x, y, 150, 18); sliders[i]->setBounds(x + 25, y + 18, 100, 88);
        }
        revLabel.setBounds(560, 450, 150, 18); rev.setBounds(570, 492, 130, 30);
    }
};

AudioProcessorEditor* FridayStutter::createEditor() { return new Editor(*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new FridayStutter(); }
