#include <juce_audio_utils/juce_audio_utils.h>
using namespace juce;

enum State { Empty, Recording, Playing, Overdubbing, Stopped };
enum Cmd { CmdA = 1, CmdB = 2, CmdClear = 4, CmdReverse = 8 };

class Looper : public AudioProcessor {
public:
    AudioProcessorValueTreeState params { *this, nullptr, "P", layout() };
    std::atomic<int> commands { 0 }, state { Empty };
    std::atomic<bool> reversed { false };
    std::atomic<float> position { 0.0f }, seconds { 0.0f };

    Looper() : AudioProcessor (BusesProperties().withInput ("In", AudioChannelSet::stereo())
                                                .withOutput ("Out", AudioChannelSet::stereo())) {}

    static AudioProcessorValueTreeState::ParameterLayout layout() {
        auto id = [] (const char* s) { return ParameterID { s, 1 }; };
        return {
            std::make_unique<AudioParameterChoice> (id ("revPedal"), "Reverse pedal", StringArray { "Record pedal", "Stop pedal", "Off" }, 1),
            std::make_unique<AudioParameterChoice> (id ("revMode"), "Reverse mode", StringArray { "Toggle (hold to flip)", "Momentary (while held)" }, 0),
            std::make_unique<AudioParameterInt> (id ("ccA"), "Record CC", 0, 127, 67),
            std::make_unique<AudioParameterInt> (id ("ccB"), "Stop CC", 0, 127, 65),
            std::make_unique<AudioParameterFloat> (id ("level"), "Loop level", 0.0f, 1.5f, 1.0f),
            std::make_unique<AudioParameterFloat> (id ("feedback"), "Overdub keep", 0.0f, 1.0f, 1.0f) };
    }
    int value (const char* n) const { return roundToInt (params.getRawParameterValue (n)->load()); }

    void prepareToPlay (double sr, int) override {
        if (sr != rate) { rate = sr; loop.setSize (2, int (sr * 120)); clear(); }
        gain.reset (sr, 0.008); dub.reset (sr, 0.008);
        for (auto& p : pedals) p = {};
        momentary = false;
    }
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout& l) const override {
        auto out = l.getMainOutputChannelSet();
        return out == l.getMainInputChannelSet() && (out == AudioChannelSet::mono() || out == AudioChannelSet::stereo());
    }

    void processBlock (AudioBuffer<float>& audio, MidiBuffer& midi) override {
        ScopedNoDenormals nd;
        const int c = commands.exchange (0);
        if (c & CmdA) tapA();
        if (c & CmdB) tapB (false);
        if (c & CmdClear) clear();
        if (c & CmdReverse) latch = ! latch;

        auto it = midi.begin();
        const float level = params.getRawParameterValue ("level")->load();
        const float keep  = params.getRawParameterValue ("feedback")->load();
        for (int i = 0; i < audio.getNumSamples(); ++i) {
            for (; it != midi.end() && (*it).samplePosition <= i; ++it) {
                const auto m = (*it).getMessage();
                if (! m.isController()) continue;
                if (m.getControllerNumber() == value ("ccA")) pedal (0, m.getControllerValue());
                else if (m.getControllerNumber() == value ("ccB")) pedal (1, m.getControllerValue());
            }
            for (int n = 0; n < 2; ++n) {
                auto& p = pedals[n];
                if (p.down && p.canHold && ! p.held && ++p.time >= int (rate * 0.4)) {
                    p.held = true;
                    if (value ("revMode") == 0) latch = ! latch; else momentary = true;
                }
            }
            sinceStop = jmin (sinceStop + 1, 1 << 30);

            const bool rev = latch != momentary;
            gain.setTargetValue (state == Playing || state == Overdubbing ? 1.0f : 0.0f);
            dub.setTargetValue (state == Overdubbing ? 1.0f : 0.0f);
            const float g = gain.getNextValue(), d = dub.getNextValue();

            if (state == Recording) {
                for (int ch = 0; ch < audio.getNumChannels(); ++ch)
                    loop.setSample (ch, length, audio.getSample (ch, i));
                if (++length >= loop.getNumSamples()) finishRecording (Playing);
            } else if (length > 0 && (state != Stopped || g > 0.0f)) {
                for (int ch = 0; ch < audio.getNumChannels(); ++ch) {
                    const float in = audio.getSample (ch, i), old = loop.getSample (ch, pos);
                    if (d > 0.0f) loop.setSample (ch, pos, old * (1.0f - d * (1.0f - keep)) + in * d);
                    audio.setSample (ch, i, in + old * g * level);
                }
                pos = (pos + (rev ? length - 1 : 1)) % length;
            }
        }
        reversed = latch != momentary;
        position = length > 0 && state != Recording ? float (pos) / float (length) : 0.0f;
        seconds = float (length / rate);
        midi.clear();
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "Reel Looper"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const String getProgramName (int) override { return {}; }
    void changeProgramName (int, const String&) override {}
    void getStateInformation (MemoryBlock& mb) override {
        if (auto xml = params.copyState().createXml()) copyXmlToBinary (*xml, mb);
    }
    void setStateInformation (const void* data, int size) override {
        if (auto xml = getXmlFromBinary (data, size)) params.replaceState (ValueTree::fromXml (*xml));
    }

private:
    struct Pedal { bool down = false, canHold = false, held = false; int time = 0; };
    Pedal pedals[2];
    AudioBuffer<float> loop;
    SmoothedValue<float> gain, dub;
    double rate = 0;
    int length = 0, pos = 0, sinceStop = 1 << 30;
    bool latch = false, momentary = false;

    void pedal (int n, int v) {
        auto& p = pedals[n];
        if (! p.down && v >= 64) {
            p = { true, value ("revPedal") == n, false, 0 };
            if (! p.canHold) tap (n);            // instant when no hold function
        } else if (p.down && v < 50) {           // hysteresis for half-pedalling
            if (p.canHold && ! p.held) tap (n);  // short press fires on release
            if (p.held) momentary = false;
            p.down = false;
        }
    }
    void tap (int n) { if (n == 0) tapA(); else tapB (true); }
    void tapA() {
        if (state == Empty) { length = 0; state = Recording; }
        else if (state == Recording) finishRecording (Playing);
        else if (state == Playing) state = Overdubbing;
        else if (state == Overdubbing) state = Playing;
        else { pos = (latch != momentary) ? length - 1 : 0; state = Playing; }
    }
    void tapB (bool fromPedal) {
        const bool twice = fromPedal && sinceStop < int (rate * 0.5);
        sinceStop = 0;
        if (twice) clear();
        else if (state == Recording) finishRecording (Stopped);
        else if (state == Stopped) { pos = (latch != momentary) ? length - 1 : 0; state = Playing; }
        else if (state != Empty) state = Stopped;
    }
    void finishRecording (State next) {
        const int fade = jmin (int (rate * 0.005), length / 2);
        loop.applyGainRamp (0, fade, 0.0f, 1.0f);
        loop.applyGainRamp (length - fade, fade, 1.0f, 0.0f);
        pos = (latch != momentary) && length > 0 ? length - 1 : 0;
        state = length > 0 ? next : Empty;
    }
    void clear() { length = pos = 0; latch = momentary = false; state = Empty; }
};

const Colour mint (0xff8fbcae), ivory (0xffeee6cc), oxblood (0xff7a1f1f), bakelite (0xff231a16), chrome (0xffc9ced1);

struct Fifties : LookAndFeel_V4 {
    Fifties() {
        setColour (TextButton::buttonColourId, ivory);
        setColour (TextButton::textColourOffId, bakelite);
        setColour (ComboBox::backgroundColourId, bakelite);
        setColour (ComboBox::textColourId, ivory);
        setColour (PopupMenu::backgroundColourId, bakelite);
        setColour (Slider::textBoxTextColourId, bakelite);
        setColour (Slider::textBoxOutlineColourId, Colours::transparentBlack);
    }
    void drawRotarySlider (Graphics& g, int x, int y, int w, int h, float v, float a0, float a1, Slider&) override {
        auto r = Rectangle<int> (x, y, w, h).toFloat().withSizeKeepingCentre (jmin (w, h) - 6.f, jmin (w, h) - 6.f);
        g.setColour (chrome); g.fillEllipse (r);
        g.setColour (bakelite); g.fillEllipse (r.reduced (5));
        Path p; p.addRoundedRectangle (-2.f, -r.getWidth() / 2 + 7, 4.f, r.getWidth() / 3, 2.f);
        g.setColour (ivory);
        g.fillPath (p, AffineTransform::rotation (a0 + v * (a1 - a0)).translated (r.getCentreX(), r.getCentreY()));
    }
};

class Editor : public AudioProcessorEditor, Timer {
public:
    Editor (Looper& l) : AudioProcessorEditor (l), proc (l) {
        setLookAndFeel (&look);
        const char* names[] = { "Record / Dub", "Stop / Play", "Reverse", "Erase" };
        const int cmds[] = { CmdA, CmdB, CmdReverse, CmdClear };
        for (int i = 0; i < 4; ++i) {
            auto& b = buttons[i]; b.setButtonText (names[i]); addAndMakeVisible (b);
            b.onClick = [this, c = cmds[i]] { proc.commands.fetch_or (c); };
        }
        const char* boxIds[] = { "revPedal", "revMode" };
        for (int i = 0; i < 2; ++i) {
            auto* p = dynamic_cast<AudioParameterChoice*> (l.params.getParameter (boxIds[i]));
            boxes[i].addItemList (p->choices, 1); addAndMakeVisible (boxes[i]);
            boxAtt[i] = std::make_unique<AudioProcessorValueTreeState::ComboBoxAttachment> (l.params, boxIds[i], boxes[i]);
        }
        const char* ids[] = { "level", "feedback", "ccA", "ccB" };
        for (int i = 0; i < 4; ++i) {
            auto& s = knobs[i];
            s.setSliderStyle (Slider::RotaryVerticalDrag);
            s.setTextBoxStyle (Slider::TextBoxBelow, false, 60, 18);
            addAndMakeVisible (s);
            knobAtt[i] = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (l.params, ids[i], s);
        }
        setSize (640, 470);
        startTimerHz (30);
    }
    ~Editor() override { setLookAndFeel (nullptr); }

    void paint (Graphics& g) override {
        g.fillAll (chrome);
        g.setColour (mint); g.fillRoundedRectangle (getLocalBounds().toFloat().reduced (10), 26);
        g.setColour (bakelite);
        g.setFont (FontOptions ("Georgia", 34, Font::bold | Font::italic));
        g.drawText ("Reel Looper", 30, 18, 300, 40, Justification::left);

        const int s = proc.state;
        const char* text[] = { "Ready", "Recording", "Playing", "Overdubbing", "Stopped" };
        g.setFont (FontOptions ("Georgia", 17, Font::plain));
        g.drawText (String (text[s]) + (proc.reversed ? ", reversed" : "") + "  " + String (proc.seconds.load(), 1) + " s",
                    270, 26, 300, 24, Justification::right);
        g.setColour (s == Recording || s == Overdubbing ? Colours::red : oxblood);
        g.fillEllipse (585, 27, 22, 22);

        for (int i = 0; i < 2; ++i) {                        // tape reels
            const Point<float> c (i == 0 ? 200.f : 440.f, 150.f);
            g.setColour (bakelite); g.fillEllipse (Rectangle<float> (164, 164).withCentre (c));
            g.setColour (chrome);   g.fillEllipse (Rectangle<float> (140, 140).withCentre (c));
            g.setColour (bakelite);
            for (int k = 0; k < 3; ++k) {
                const float a = angle + k * MathConstants<float>::twoPi / 3;
                g.fillEllipse (Rectangle<float> (42, 42).withCentre (c.getPointOnCircumference (41, a)));
            }
            g.setColour (oxblood); g.fillEllipse (Rectangle<float> (30, 30).withCentre (c));
        }
        g.setColour (bakelite); g.drawLine (200, 232, 440, 232, 4);
        g.setColour (oxblood);  g.fillRect (200.f + 236.f * proc.position.load(), 224.f, 4.f, 16.f);

        g.setColour (bakelite); g.setFont (FontOptions ("Georgia", 14, Font::plain));
        const char* labels[] = { "Loop level", "Overdub keep", "Record CC", "Stop CC" };
        for (int i = 0; i < 4; ++i) g.drawText (labels[i], 40 + i * 145, 357, 125, 18, Justification::centred);
        g.drawText ("Hold for reverse on", 40, 252, 270, 18, Justification::left);
        g.drawText ("Reverse behaviour", 330, 252, 270, 18, Justification::left);
    }
    void resized() override {
        boxes[0].setBounds (40, 272, 270, 26); boxes[1].setBounds (330, 272, 270, 26);
        for (int i = 0; i < 4; ++i) {
            buttons[i].setBounds (40 + i * 141, 310, 137, 38);
            knobs[i].setBounds (40 + i * 145, 376, 125, 76);
        }
    }
private:
    void timerCallback() override {
        const int s = proc.state;
        if (s == Recording || s == Playing || s == Overdubbing) angle += proc.reversed ? -0.12f : 0.12f;
        repaint();
    }
    Looper& proc;
    Fifties look;
    TextButton buttons[4];
    ComboBox boxes[2];
    Slider knobs[4];
    std::unique_ptr<AudioProcessorValueTreeState::ComboBoxAttachment> boxAtt[2];
    std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment> knobAtt[4];
    float angle = 0;
};

AudioProcessorEditor* Looper::createEditor() { return new Editor (*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Looper(); }
