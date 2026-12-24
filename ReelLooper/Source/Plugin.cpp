#include <juce_audio_utils/juce_audio_utils.h>
#include <array>
#include <algorithm>
#include <cmath>

using namespace juce;

namespace
{
enum LoopState { Empty, Recording, Playing, Overdubbing, Stopped };

enum Command
{
    RecordDub = 1 << 0, StopLoop = 1 << 1, ClearLoop = 1 << 2,
    UndoLoop = 1 << 3, ReverseLoop = 1 << 4, MultiplyLoop = 1 << 5,
    HalfSpeed = 1 << 6, DoubleSpeed = 1 << 7
};

constexpr int trackCount = 8;
constexpr double maxLoopSeconds = 30.0;

const Colour ink       (0xff111115);
const Colour panel     (0xff202027);
const Colour pink      (0xffffa9c9);
const Colour palePink  (0xffffd9e6);
const Colour mint      (0xffa9d8c9);
const Colour grey      (0xff918a94);

const char* stateName (int s)
{
    switch (s)
    {
        case Recording: return "REC";
        case Playing: return "PLAY";
        case Overdubbing: return "DUB";
        case Stopped: return "STOP";
        default: return "EMPTY";
    }
}
}

class ReelLooper final : public AudioProcessor
{
public:
    AudioProcessorValueTreeState params { *this, nullptr, "PARAMETERS", createLayout() };

    ReelLooper()
        : AudioProcessor (BusesProperties()
            .withInput ("Input", AudioChannelSet::stereo(), true)
            .withOutput ("Output", AudioChannelSet::stereo(), true))
    {}

    static AudioProcessorValueTreeState::ParameterLayout createLayout()
    {
        using P = AudioProcessorValueTreeState;
        std::vector<std::unique_ptr<RangedAudioParameter>> p;
        auto id = [] (const char* s) { return ParameterID { s, 1 }; };
        p.push_back (std::make_unique<AudioParameterInt> (id ("recordCC"), "Record / Dub CC", 0, 127, 67));
        p.push_back (std::make_unique<AudioParameterInt> (id ("stopCC"), "Stop CC", 0, 127, 65));
        p.push_back (std::make_unique<AudioParameterInt> (id ("reverseCC"), "Reverse CC", 0, 127, 64));
        p.push_back (std::make_unique<AudioParameterFloat> (id ("feedback"), "Overdub feedback",
            NormalisableRange<float> (0.0f, 1.0f), 0.96f));
        p.push_back (std::make_unique<AudioParameterFloat> (id ("wet"), "Loop level",
            NormalisableRange<float> (0.0f, 1.5f), 1.0f));
        p.push_back (std::make_unique<AudioParameterFloat> (id ("input"), "Input to loop",
            NormalisableRange<float> (0.0f, 2.0f), 1.0f));
        return { p.begin(), p.end() };
    }

    void prepareToPlay (double sampleRate, int) override
    {
        sampleRateHz = sampleRate;
        const int capacity = jmax (1, (int) std::ceil (sampleRateHz * maxLoopSeconds));
        for (auto& t : tracks)
        {
            t.audio.setSize (2, capacity, false, true, true);
            t.audio.clear();
            t.length.store (0);
            t.position.store (0);
            t.state.store (Empty);
            t.speed.store (1.0f);
            t.reverse.store (false);
            t.mute.store (false);
            t.solo.store (false);
        }
        undoBuffer.setSize (2, capacity, false, true, true);
        undoBuffer.clear();
        undoTrack = -1;
        undoLength = 0;
        undoValid = false;
        pedalDown.fill (false);
    }

    void releaseResources() override {}

    bool isBusesLayoutSupported (const BusesLayout& layouts) const override
    {
        const auto in = layouts.getMainInputChannelSet();
        const auto out = layouts.getMainOutputChannelSet();
        return in == out && (out == AudioChannelSet::mono() || out == AudioChannelSet::stereo());
    }

    void processBlock (AudioBuffer<float>& buffer, MidiBuffer& midi) override
    {
        ScopedNoDenormals noDenormals;
        const int commandBits = commands.exchange (0, std::memory_order_acq_rel);
        applyCommands (commandBits);

        const float feedback = params.getRawParameterValue ("feedback")->load();
        const float wet = params.getRawParameterValue ("wet")->load();
        const float inputGain = params.getRawParameterValue ("input")->load();
        const int recordCC = (int) params.getRawParameterValue ("recordCC")->load();
        const int stopCC = (int) params.getRawParameterValue ("stopCC")->load();
        const int reverseCC = (int) params.getRawParameterValue ("reverseCC")->load();

        auto midiIt = midi.begin();
        const int numChannels = buffer.getNumChannels();
        const int numSamples = buffer.getNumSamples();

        bool anySolo = false;
        for (const auto& t : tracks)
            anySolo = anySolo || t.solo.load (std::memory_order_relaxed);

        for (int i = 0; i < numSamples; ++i)
        {
            for (; midiIt != midi.end() && (*midiIt).samplePosition <= i; ++midiIt)
            {
                const auto msg = (*midiIt).getMessage();
                if (! msg.isController())
                    continue;

                const int cc = msg.getControllerNumber();
                const bool down = msg.getControllerValue() >= 64;
                if (cc == recordCC)
                {
                    if (down && ! pedalDown[0]) commands.fetch_or (RecordDub);
                    pedalDown[0] = down;
                }
                else if (cc == stopCC)
                {
                    if (down && ! pedalDown[1]) commands.fetch_or (StopLoop);
                    pedalDown[1] = down;
                }
                else if (cc == reverseCC)
                {
                    if (down && ! pedalDown[2]) commands.fetch_or (ReverseLoop);
                    pedalDown[2] = down;
                }
            }

            const float inL = buffer.getSample (0, i) * inputGain;
            const float inR = numChannels > 1 ? buffer.getSample (1, i) * inputGain : inL;
            float sumL = 0.0f, sumR = 0.0f;

            for (int ti = 0; ti < trackCount; ++ti)
            {
                auto& t = tracks[(size_t) ti];
                const int s = t.state.load (std::memory_order_relaxed);
                int len = t.length.load (std::memory_order_relaxed);

                if (s == Recording)
                {
                    if (len < t.audio.getNumSamples())
                    {
                        t.audio.setSample (0, len, inL);
                        t.audio.setSample (1, len, inR);
                        ++len;
                        t.length.store (len, std::memory_order_relaxed);
                        t.position.store (len, std::memory_order_relaxed);
                    }
                    if (len >= t.audio.getNumSamples())
                    {
                        t.state.store (Playing, std::memory_order_relaxed);
                        t.position.store (0, std::memory_order_relaxed);
                    }
                    continue;
                }

                if ((s != Playing && s != Overdubbing) || len <= 0)
                    continue;

                if (t.mute.load (std::memory_order_relaxed)
                    || (anySolo && ! t.solo.load (std::memory_order_relaxed)))
                {
                    advancePosition (t, len);
                    continue;
                }

                const double p = t.playPosition;
                const int p0 = jlimit (0, len - 1, (int) p);
                const int p1 = (p0 + 1) % len;
                const float frac = (float) (p - p0);
                const float oldL = t.audio.getSample (0, p0) * (1.0f - frac)
                                 + t.audio.getSample (0, p1) * frac;
                const float oldR = t.audio.getSample (1, p0) * (1.0f - frac)
                                 + t.audio.getSample (1, p1) * frac;

                if (s == Overdubbing && ti == selectedTrack.load())
                {
                    t.audio.setSample (0, p0, oldL * feedback + inL);
                    t.audio.setSample (1, p0, oldR * feedback + inR);
                }

                const float trackGain = t.gain.load (std::memory_order_relaxed) * wet;
                sumL += oldL * trackGain;
                sumR += oldR * trackGain;
                advancePosition (t, len);
            }

            buffer.setSample (0, i, buffer.getSample (0, i) + sumL);
            if (numChannels > 1)
                buffer.setSample (1, i, buffer.getSample (1, i) + sumR);
        }
        midi.clear();
    }

    void queue (int command) { commands.fetch_or (command, std::memory_order_release); }
    void select (int index) { selectedTrack.store (jlimit (0, trackCount - 1, index)); }
    int getSelected() const { return selectedTrack.load(); }
    int getTrackState (int i) const { return tracks[(size_t) i].state.load(); }
    int getTrackLength (int i) const { return tracks[(size_t) i].length.load(); }
    float getTrackPosition (int i) const
    {
        const auto& t = tracks[(size_t) i];
        const int len = t.length.load();
        return len > 0 ? (float) t.position.load() / (float) len : 0.0f;
    }
    void toggleMute (int i) { tracks[(size_t) i].mute.store (! tracks[(size_t) i].mute.load()); }
    void toggleSolo (int i) { tracks[(size_t) i].solo.store (! tracks[(size_t) i].solo.load()); }
    bool isMuted (int i) const { return tracks[(size_t) i].mute.load(); }
    bool isSolo (int i) const { return tracks[(size_t) i].solo.load(); }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "Shadow Cabinet Loop Engine"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return maxLoopSeconds; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const String getProgramName (int) override { return {}; }
    void changeProgramName (int, const String&) override {}

    void getStateInformation (MemoryBlock& dest) override
    {
        auto state = params.copyState();
        for (int i = 0; i < trackCount; ++i)
        {
            auto child = ValueTree ("TRACK");
            child.setProperty ("index", i, nullptr);
            child.setProperty ("mute", tracks[(size_t) i].mute.load(), nullptr);
            child.setProperty ("solo", tracks[(size_t) i].solo.load(), nullptr);
            child.setProperty ("gain", tracks[(size_t) i].gain.load(), nullptr);
            state.appendChild (child, nullptr);
        }
        if (auto xml = state.createXml())
            copyXmlToBinary (*xml, dest);
    }

    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size))
        {
            auto restored = ValueTree::fromXml (*xml);
            if (restored.isValid())
            {
                params.replaceState (restored);
                for (int i = 0; i < restored.getNumChildren(); ++i)
                {
                    auto child = restored.getChild (i);
                    if (child.hasType ("TRACK"))
                    {
                        const int index = (int) child.getProperty ("index", -1);
                        if (isPositiveAndBelow (index, trackCount))
                        {
                            tracks[(size_t) index].mute.store ((bool) child.getProperty ("mute", false));
                            tracks[(size_t) index].solo.store ((bool) child.getProperty ("solo", false));
                            tracks[(size_t) index].gain.store ((float) child.getProperty ("gain", 1.0f));
                        }
                    }
                }
            }
        }
    }

private:
    struct Track
    {
        AudioBuffer<float> audio;
        std::atomic<int> state { Empty }, length { 0 }, position { 0 };
        std::atomic<float> gain { 1.0f }, speed { 1.0f };
        std::atomic<bool> reverse { false }, mute { false }, solo { false };
        double playPosition = 0.0;
    };

    std::array<Track, trackCount> tracks;
    AudioBuffer<float> undoBuffer;
    std::atomic<int> commands { 0 }, selectedTrack { 0 };
    std::array<bool, 3> pedalDown { false, false, false };
    double sampleRateHz = 44100.0;
    int undoTrack = -1, undoLength = 0;
    bool undoValid = false;

    void advancePosition (Track& t, int len)
    {
        const double step = jlimit (0.25, 4.0, (double) t.speed.load());
        t.playPosition += t.reverse.load() ? -step : step;
        while (t.playPosition >= len) t.playPosition -= len;
        while (t.playPosition < 0.0) t.playPosition += len;
        t.position.store ((int) t.playPosition, std::memory_order_relaxed);
    }

    void applyCommands (int bits)
    {
        auto& t = tracks[(size_t) selectedTrack.load()];
        if (bits & RecordDub)
        {
            const int s = t.state.load();
            if (s == Empty)
            {
                t.audio.clear();
                t.length.store (0);
                t.playPosition = 0.0;
                t.state.store (Recording);
            }
            else if (s == Recording)
                t.state.store (Playing);
            else if (s == Playing || s == Stopped)
            {
                const int len = t.length.load();
                if (len > 0 && undoBuffer.getNumSamples() >= len)
                {
                    undoBuffer.copyFrom (0, 0, t.audio, 0, 0, len);
                    undoBuffer.copyFrom (1, 0, t.audio, 1, 0, len);
                    undoTrack = selectedTrack.load();
                    undoLength = len;
                    undoValid = true;
                }
                t.state.store (Overdubbing);
            }
            else if (s == Overdubbing)
                t.state.store (Playing);
        }

        if (bits & StopLoop)
        {
            if (t.state.load() == Recording)
                t.state.store (t.length.load() > 0 ? Playing : Empty);
            else if (t.state.load() != Empty)
                t.state.store (Stopped);
        }

        if (bits & ClearLoop)
        {
            t.audio.clear();
            t.length.store (0);
            t.position.store (0);
            t.playPosition = 0.0;
            t.state.store (Empty);
            if (undoTrack == selectedTrack.load()) undoValid = false;
        }

        if ((bits & UndoLoop) && undoValid && undoTrack == selectedTrack.load())
        {
            const int len = jmin (undoLength, t.audio.getNumSamples());
            t.audio.copyFrom (0, 0, undoBuffer, 0, 0, len);
            t.audio.copyFrom (1, 0, undoBuffer, 1, 0, len);
            t.length.store (len);
            t.state.store (Playing);
            undoValid = false;
        }

        if (bits & ReverseLoop)
            t.reverse.store (! t.reverse.load());

        if (bits & MultiplyLoop)
        {
            const int len = t.length.load();
            if (len > 0 && len * 2 <= t.audio.getNumSamples())
            {
                t.audio.copyFrom (0, len, t.audio, 0, 0, len);
                t.audio.copyFrom (1, len, t.audio, 1, 0, len);
                t.length.store (len * 2);
            }
        }

        if (bits & HalfSpeed) t.speed.store (0.5f);
        if (bits & DoubleSpeed) t.speed.store (2.0f);
    }

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (ReelLooper)
};

class LoopLookAndFeel final : public LookAndFeel_V4
{
public:
    LoopLookAndFeel()
    {
        setColour (TextButton::buttonColourId, panel);
        setColour (TextButton::textColourOffId, palePink);
        setColour (TextButton::textColourOnId, ink);
        setColour (Slider::rotarySliderFillColourId, pink);
        setColour (Slider::rotarySliderOutlineColourId, grey);
        setColour (Slider::thumbColourId, palePink);
        setColour (Slider::textBoxTextColourId, palePink);
        setColour (Slider::textBoxBackgroundColourId, panel);
        setColour (Slider::textBoxOutlineColourId, Colours::transparentBlack);
    }
};

class LoopEditor final : public AudioProcessorEditor, private Timer
{
public:
    explicit LoopEditor (ReelLooper& p) : AudioProcessorEditor (p), proc (p)
    {
        setLookAndFeel (&look);
        setSize (760, 590);

        title.setText ("SHADOW CABINET", dontSendNotification);
        title.setFont (FontOptions ("Arial", 25.0f, Font::bold));
        title.setColour (Label::textColourId, pink);
        addAndMakeVisible (title);

        subtitle.setText ("LOOP ENGINE  /  EIGHT-TRACK PERFORMANCE RECORDER", dontSendNotification);
        subtitle.setFont (FontOptions ("Arial", 10.0f, Font::bold));
        subtitle.setColour (Label::textColourId, grey);
        addAndMakeVisible (subtitle);

        const char* names[] = { "REC / DUB", "STOP", "UNDO", "CLEAR", "REVERSE", "×2", "½ SPEED" };
        const int cmds[] = { RecordDub, StopLoop, UndoLoop, ClearLoop, ReverseLoop, MultiplyLoop, HalfSpeed };
        for (int i = 0; i < 7; ++i)
        {
            transport[(size_t) i].setButtonText (names[i]);
            transport[(size_t) i].onClick = [this, c = cmds[i]] { proc.queue (c); };
            addAndMakeVisible (transport[(size_t) i]);
        }
        transport[5].onClick = [this] { proc.queue (DoubleSpeed); };

        for (int i = 0; i < trackCount; ++i)
        {
            auto& row = rows[(size_t) i];
            row.select.setButtonText ("TRACK " + String (i + 1));
            row.select.onClick = [this, i] { proc.select (i); };
            row.mute.setButtonText ("M");
            row.mute.onClick = [this, i] { proc.toggleMute (i); };
            row.solo.setButtonText ("S");
            row.solo.onClick = [this, i] { proc.toggleSolo (i); };
            addAndMakeVisible (row.select);
            addAndMakeVisible (row.mute);
            addAndMakeVisible (row.solo);
        }

        addAndMakeVisible (feedback);
        addAndMakeVisible (wet);
        feedback.setSliderStyle (Slider::RotaryHorizontalVerticalDrag);
        wet.setSliderStyle (Slider::RotaryHorizontalVerticalDrag);
        feedback.setTextBoxStyle (Slider::TextBoxBelow, false, 62, 18);
        wet.setTextBoxStyle (Slider::TextBoxBelow, false, 62, 18);
        feedbackAttachment = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (proc.params, "feedback", feedback);
        wetAttachment = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (proc.params, "wet", wet);

        startTimerHz (20);
    }

    ~LoopEditor() override { setLookAndFeel (nullptr); }

    void paint (Graphics& g) override
    {
        g.fillAll (ink);
        auto bounds = getLocalBounds().toFloat().reduced (12.0f);
        g.setColour (panel);
        g.fillRoundedRectangle (bounds, 14.0f);
        g.setColour (pink.withAlpha (0.65f));
        g.drawRoundedRectangle (bounds, 14.0f, 1.2f);
        g.setColour (pink);
        g.fillRoundedRectangle (Rectangle<float> (18, 80, 724, 1.5f), 1.0f);

        g.setColour (grey);
        g.setFont (FontOptions ("Arial", 10.0f, Font::bold));
        g.drawText ("TRACK / STATE", 34, 93, 190, 18, Justification::left);
        g.drawText ("POSITION", 258, 93, 100, 18, Justification::left);
        g.drawText ("MUTE", 622, 93, 45, 18, Justification::centred);
        g.drawText ("SOLO", 682, 93, 45, 18, Justification::centred);

        g.setColour (grey);
        g.drawText ("OVERDUB FEEDBACK", 44, 493, 150, 16, Justification::centred);
        g.drawText ("LOOP LEVEL", 235, 493, 150, 16, Justification::centred);
        g.setColour (mint);
        g.setFont (FontOptions ("Arial", 10.0f));
        g.drawText ("MIDI: Record CC 67   /   Stop CC 65   /   Reverse CC 64",
                    410, 520, 315, 16, Justification::right);
        g.setColour (grey);
        g.drawText ("30s MAX PER TRACK  •  SESSION AUDIO IS NOT YET PERSISTED IN PROJECT STATE",
                    34, 558, 690, 16, Justification::centred);
    }

    void resized() override
    {
        title.setBounds (32, 20, 400, 34);
        subtitle.setBounds (34, 54, 500, 18);

        for (int i = 0; i < 7; ++i)
            transport[(size_t) i].setBounds (28 + i * 101, 116, 94, 34);

        for (int i = 0; i < trackCount; ++i)
        {
            const int y = 166 + i * 37;
            auto& row = rows[(size_t) i];
            row.select.setBounds (34, y, 170, 28);
            row.mute.setBounds (620, y, 42, 28);
            row.solo.setBounds (678, y, 42, 28);
        }

        feedback.setBounds (65, 505, 105, 72);
        wet.setBounds (255, 505, 105, 72);
    }

private:
    struct TrackRow { TextButton select, mute, solo; };
    void timerCallback() override
    {
        for (int i = 0; i < trackCount; ++i)
        {
            auto& row = rows[(size_t) i];
            const int s = proc.getTrackState (i);
            row.select.setButtonText ("TRACK " + String (i + 1) + "    " + stateName (s));
            row.select.setColour (TextButton::buttonColourId,
                proc.getSelected() == i ? pink : panel);
            row.select.setColour (TextButton::textColourOffId,
                proc.getSelected() == i ? ink : palePink);
            row.mute.setColour (TextButton::buttonColourId, proc.isMuted (i) ? pink : panel);
            row.solo.setColour (TextButton::buttonColourId, proc.isSolo (i) ? mint : panel);
        }
        repaint();
    }

    ReelLooper& proc;
    LoopLookAndFeel look;
    Label title, subtitle;
    std::array<TextButton, 7> transport;
    std::array<TrackRow, trackCount> rows;
    Slider feedback, wet;
    std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment> feedbackAttachment, wetAttachment;
};

AudioProcessorEditor* ReelLooper::createEditor() { return new LoopEditor (*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new ReelLooper(); }
