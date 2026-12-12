#include <juce_audio_utils/juce_audio_utils.h>
#include <cmath>
#include <vector>

static const juce::StringArray keyNames { "C","C#","D","D#","E","F","F#","G","G#","A","A#","B" };
static const juce::StringArray scaleNames { "Chromatic","Major","Minor" };

static const juce::String heart = juce::String::fromUTF8 ("\xf0\x9f\x92\x95");

class LoveTune : public juce::AudioProcessor
{
public:
    juce::AudioProcessorValueTreeState params;
    std::atomic<int> shownNote { -1 }, shownCents { 0 };

    LoveTune() : AudioProcessor (BusesProperties()
                    .withInput ("In", juce::AudioChannelSet::stereo(), true)
                    .withOutput ("Out", juce::AudioChannelSet::stereo(), true)),
                params (*this, nullptr, "STATE", layout()) {}

    static juce::AudioProcessorValueTreeState::ParameterLayout layout()
    {
        using juce::ParameterID;
        return {
            std::make_unique<juce::AudioParameterChoice> (ParameterID { "key", 1 }, "Key", keyNames, 0),
            std::make_unique<juce::AudioParameterChoice> (ParameterID { "scale", 1 }, "Scale", scaleNames, 1),
            std::make_unique<juce::AudioParameterFloat> (ParameterID { "speed", 1 }, "Retune Speed",
                juce::NormalisableRange<float> (0.0f, 100.0f,   // knob runs 100 -> 0
                    [] (float, float, float p) { return 100.0f * (1.0f - p); },
                    [] (float, float, float v) { return 1.0f - v / 100.0f; }), 10.0f),
            std::make_unique<juce::AudioParameterFloat> (ParameterID { "amount", 1 }, "Amount", 0.0f, 100.0f, 100.0f),
            std::make_unique<juce::AudioParameterFloat> (ParameterID { "tune", 1 }, "Tuning Hz", 430.0f, 450.0f, 440.0f),
            std::make_unique<juce::AudioParameterFloat> (ParameterID { "mix", 1 }, "Mix", 0.0f, 100.0f, 100.0f),
            std::make_unique<juce::AudioParameterFloat> (ParameterID { "harmony", 1 }, "Harmony", 0.0f, 100.0f, 0.0f) };
    }

    void prepareToPlay (double rate, int) override
    {
        sr = rate;
        maxTau = (int) (sr / 70.0);
        minTau = (int) (sr / 1000.0);
        hop = (int) (sr / 100.0);
        for (auto& r : ring) r.assign (size, 0.0f);
        mono.assign (size, 0.0f);
        frame.assign ((size_t) maxTau * 2, 0.0f);
        diff.assign ((size_t) maxTau + 1, 1.0f);
        write = count = 0;
        period = sr / 200.0;
        delay = oldDelay = 64.0;
        fade = 0;
        target = current = 0.0;
        for (auto& v : voices) v = {};
        voiceGain = 0.0f;
        voiced = false;
    }
    void releaseResources() override {}

    bool isBusesLayoutSupported (const BusesLayout& l) const override
    {
        auto out = l.getMainOutputChannelSet();
        return out == l.getMainInputChannelSet()
            && (out == juce::AudioChannelSet::mono() || out == juce::AudioChannelSet::stereo());
    }

    using juce::AudioProcessor::processBlock;
    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;
        const int channels = juce::jmin (2, buffer.getNumChannels());
        const float speed = *params.getRawParameterValue ("speed");
        const double amount = *params.getRawParameterValue ("amount") / 100.0;
        const double glide = speed < 0.5f ? 1.0 : 1.0 - std::exp (-1.0 / (speed * 0.001 * sr));

        const float mix = *params.getRawParameterValue ("mix") / 100.0f;

        const float harmony = *params.getRawParameterValue ("harmony") / 100.0f;

        for (int i = 0; i < buffer.getNumSamples(); ++i)
        {
            float sum = 0.0f;
            for (int c = 0; c < channels; ++c)
            {
                ring[c][write] = buffer.getSample (c, i);
                sum += ring[c][write];
            }
            mono[write] = sum / (float) channels;

            if (++count >= hop) { count = 0; analyse(); }

            current += (target - current) * glide;
            const double step = 1.0 - std::pow (2.0, current * amount / 12.0);
            delay = juce::jmax (2.0, delay + step);
            oldDelay = juce::jmax (2.0, oldDelay + step);

            // jump by exactly one voice cycle, so the splice is seamless
            if (fade == 0 && (delay < 64.0 || delay > 64.0 + period + 2.0))
            {
                oldDelay = delay;
                if (delay < 64.0) delay += period;
                else while (delay > 64.0 + period) delay -= period;
                fadeLength = fade = juce::jlimit (16, 256, (int) (period * 0.5));
            }

            // two harmony voices, silent on breaths and consonants
            voiceGain += ((voiced ? harmony : 0.0f) - voiceGain) * 0.002f;
            float level[2];
            for (int v = 0; v < 2; ++v)
            {
                auto& h = voices[v];
                const double s = 1.0 - std::pow (2.0, (current * amount + interval[v]) / 12.0);
                h.d = juce::jmax (2.0, h.d + s);
                h.od = juce::jmax (2.0, h.od + s);
                if (h.fade == 0 && (h.d < 200.0 || h.d > 202.0 + period))
                {
                    h.od = h.d;
                    if (h.d < 200.0) h.d += period;
                    else while (h.d > 200.0 + period) h.d -= period;
                    h.len = h.fade = juce::jlimit (16, 256, (int) (period * 0.5));
                }
                level[v] = (float) h.fade / (float) h.len;
                if (h.fade > 0) --h.fade;
            }

            const float old = fade > 0 ? (float) fade / (float) fadeLength : 0.0f;
            for (int c = 0; c < channels; ++c)
            {
                const float wet = read (ring[c], delay) * (1.0f - old) + read (ring[c], oldDelay) * old;
                const float dry = read (ring[c], 64.0 + period * 0.5);
                float choir = 0.0f;
                for (int v = 0; v < 2; ++v)
                    choir += (read (ring[c], voices[v].d) * (1.0f - level[v])
                              + read (ring[c], voices[v].od) * level[v]) * (v == c ? 1.0f : 0.35f);
                buffer.setSample (c, i, (dry + (wet - dry) * mix + choir * voiceGain) / (1.0f + 0.6f * voiceGain));
            }
            if (fade > 0) --fade;
            write = (write + 1) & (size - 1);
        }
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "LoveTune"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.05; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& data) override
    {
        if (auto xml = params.copyState().createXml()) copyXmlToBinary (*xml, data);
    }
    void setStateInformation (const void* data, int bytes) override
    {
        if (auto xml = getXmlFromBinary (data, bytes))
            params.replaceState (juce::ValueTree::fromXml (*xml));
    }

private:
    static constexpr int size = 16384;
    struct Voice { double d = 200.0, od = 200.0; int fade = 0, len = 1; };
    Voice voices[2];
    double interval[2] { 4.0, 7.0 };
    float voiceGain = 0.0f;
    bool voiced = false;
    double last[2] {};
    std::vector<float> ring[2], mono, frame, diff;
    double sr = 44100, period = 220, delay = 64, oldDelay = 64, target = 0, current = 0;
    int write = 0, count = 0, hop = 441, maxTau = 630, minTau = 44, fade = 0, fadeLength = 1;

    // read d samples behind the write head, with linear interpolation
    float read (const std::vector<float>& r, double d) const
    {
        const double pos = write - d + size;
        const int i = (int) pos;
        const float f = (float) (pos - i);
        return r[i & (size - 1)] * (1.0f - f) + r[(i + 1) & (size - 1)] * f;
    }

    // YIN pitch detection, then snap to the nearest note in the scale
    void analyse()
    {
        const int n = maxTau * 2;
        for (int i = 0; i < n; ++i)
            frame[i] = mono[(write - n + 1 + i + size) & (size - 1)];

        double running = 0.0;
        int best = -1;
        for (int tau = 1; tau <= maxTau; ++tau)
        {
            float d = 0.0f;
            for (int i = 0; i < maxTau; ++i)
            {
                const float x = frame[i] - frame[i + tau];
                d += x * x;
            }
            running += d;
            diff[tau] = running > 0.0 ? (float) (d * tau / running) : 1.0f;
        }
        for (int tau = juce::jmax (2, minTau); tau < maxTau; ++tau)
            if (diff[tau] < 0.15f)
            {
                while (tau + 1 < maxTau && diff[tau + 1] < diff[tau]) ++tau;
                best = tau;
                break;
            }

        if (best < 0) { target = 0.0; shownNote = -1; voiced = false; return; }

        const double a = diff[best - 1], b = diff[best], c = diff[best + 1];
        const double bend = a - 2.0 * b + c;
        const double found = best + (bend != 0.0 ? 0.5 * (a - c) / bend : 0.0);
        if (! voiced) last[0] = last[1] = found;
        period = juce::jmax (juce::jmin (found, last[0]), juce::jmin (juce::jmax (found, last[0]), last[1]));
        last[1] = last[0];
        last[0] = found;

        const double midi = 69.0 + 12.0 * std::log2 (sr / period / *params.getRawParameterValue ("tune"));
        const int key = (int) *params.getRawParameterValue ("key");
        const int scale = (int) *params.getRawParameterValue ("scale");
        const int masks[] = { 0xFFF, 0xAB5, 0x5AD };

        int note = 0;
        double closest = 100.0;
        for (int m = (int) midi - 2; m <= (int) midi + 3; ++m)
            if ((masks[scale] >> ((m - key + 120) % 12)) & 1)
                if (std::abs (m - midi) < closest) { closest = std::abs (m - midi); note = m; }

        target = note - midi;
        voiced = true;

        // a third and a fifth above, staying inside the scale
        interval[0] = 4.0;
        interval[1] = 7.0;
        if (scale != 0)
            for (int m = note + 1, steps = 0; steps < 4; ++m)
                if ((masks[scale] >> ((m - key + 120) % 12)) & 1)
                {
                    if (++steps == 2) interval[0] = m - note;
                    if (steps == 4) interval[1] = m - note;
                }
        shownNote = note % 12;
        shownCents = juce::roundToInt ((midi - note) * 100.0);
    }
};

struct PinkLook : juce::LookAndFeel_V4
{
    void drawRotarySlider (juce::Graphics& g, int x, int y, int w, int h, float pos,
                           float start, float end, juce::Slider&) override
    {
        const auto c = juce::Rectangle<int> (x, y, w, h).toFloat().getCentre();
        const float r = juce::jmin (w, h) * 0.5f - 6.0f, angle = start + pos * (end - start);
        g.setColour (juce::Colour (0xffffb3d4));
        g.setFont (juce::FontOptions (11.0f));
        for (int i = 0; i <= 8; ++i)
        {
            const auto p = c.getPointOnCircumference (r, start + (end - start) * i / 8.0f);
            g.drawText (heart, juce::Rectangle<float> (16, 16).withCentre (p), juce::Justification::centred);
        }
        g.setColour (juce::Colour (0xff1f0713));
        g.fillEllipse (c.x - r + 7, c.y - r + 7, (r - 7) * 2, (r - 7) * 2);
        g.setColour (juce::Colour (0xffa85a80));
        g.drawEllipse (c.x - r + 7, c.y - r + 7, (r - 7) * 2, (r - 7) * 2, 2.0f);
        g.setColour (juce::Colour (0xffff4fa0));
        g.drawLine ({ c.getPointOnCircumference (6.0f, angle), c.getPointOnCircumference (r - 9.0f, angle) }, 4.0f);
    }
};

class Editor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit Editor (LoveTune& p) : AudioProcessorEditor (p), plugin (p)
    {
        const auto red = juce::Colour (0xffff4fa0), dark = juce::Colour (0xff3a0f24);
        look.setColour (juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
        look.setColour (juce::ComboBox::backgroundColourId, dark);
        look.setColour (juce::ComboBox::outlineColourId, red);
        look.setColour (juce::PopupMenu::backgroundColourId, dark);
        look.setColour (juce::PopupMenu::highlightedBackgroundColourId, red);
        setLookAndFeel (&look);

        key.addItemList (keyNames, 1);
        scale.addItemList (scaleNames, 1);
        addAndMakeVisible (key);
        addAndMakeVisible (scale);
        keyLink = std::make_unique<ComboLink> (p.params, "key", key);
        scaleLink = std::make_unique<ComboLink> (p.params, "scale", scale);

        const char* ids[] = { "speed", "amount", "tune", "mix", "harmony" };
        for (int i = 0; i < 5; ++i)
        {
            knobs[i].setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
            knobs[i].setTextBoxStyle (juce::Slider::TextBoxBelow, false, 80, 20);
            addAndMakeVisible (knobs[i]);
            links[i] = std::make_unique<SliderLink> (p.params, ids[i], knobs[i]);
        }
        setSize (720, 580);
        wasZero = knobs[0].getValue() <= 0.5;
        startTimerHz (30);
    }
    ~Editor() override { setLookAndFeel (nullptr); }

    void paint (juce::Graphics& g) override
    {
        const auto red = juce::Colour (0xffff4fa0), dark = juce::Colour (0xff3a0f24);
        g.fillAll (juce::Colour (0xff2b0a1a));
        juce::Random random (11);   // hearts floating up, twice as many at retune 0
        for (int i = 0; i < (wasZero ? 44 : 22); ++i)
        {
            const float size = 14.0f + random.nextFloat() * 22.0f, rise = 0.5f + random.nextFloat();
            const float x = random.nextFloat() * getWidth() + 10.0f * std::sin (frame * 0.04f + i);
            const float span = getHeight() + 60.0f;
            const float y = span - std::fmod (random.nextFloat() * span + frame * rise, span) - 30.0f;
            g.setColour (juce::Colours::white.withAlpha (0.75f));
            g.setFont (juce::FontOptions (size));
            g.drawText (heart, juce::Rectangle<float> (50, 50).withCentre ({ x, y }), juce::Justification::centred);
        }
        g.setColour (red);
        g.fillRect (0, 0, getWidth(), 56);
        g.setColour (juce::Colours::black);
        g.fillRect (210, 76, 300, 240);
        g.setColour (juce::Colour (0xffa85a80));
        g.drawRect (210, 76, 300, 240, 3);
        for (int sx : { 10, getWidth() - 18 })
            for (int sy : { 66, getHeight() - 14 })
                g.fillEllipse ((float) sx, (float) sy, 8.0f, 8.0f);
        g.setColour (red);
        g.fillRect (0, 56, getWidth(), 1);
        g.setColour (juce::Colours::white);
        g.setFont (juce::FontOptions (30.0f, juce::Font::bold));
        g.drawText ("LoveTune", 20, 0, 200, 56, juce::Justification::centredLeft);

        const int note = plugin.shownNote, cents = note < 0 ? 0 : plugin.shownCents.load();
        g.setFont (juce::FontOptions (juce::Font::getDefaultMonospacedFontName(), 100.0f, juce::Font::bold));
        g.setColour (red);
        g.drawText (note < 0 ? juce::String ("--") : keyNames[note], 210, 95, 300, 120, juce::Justification::centred);

        // pitch ruler: how far the singer is from the note, -50 to +50 cents
        const int lit = juce::jlimit (0, 20, 10 + juce::roundToInt (cents / 5.0));
        for (int i = 0; i <= 20; ++i)
        {
            const bool on = note >= 0 && (i - 10) * (i - lit) <= 0;
            g.setColour (on ? red : juce::Colour (0xff5c1f3d));
            g.fillRect (236 + i * 12, i == 10 ? 232 : 240, 6, i == 10 ? 40 : 24);
        }
        g.setColour (juce::Colours::white);
        g.setFont (juce::FontOptions (14.0f));
        g.drawText (juce::String (cents) + " cents", 210, 282, 300, 20, juce::Justification::centred);
        const char* labels[] = { "Retune (ms)", "Amount (%)", "Tuning (Hz)", "Mix (%)", "Harmony (%)" };
        for (int i = 0; i < 5; ++i)
            g.drawText (labels[i], knobs[i].getX(), knobs[i].getY() - 18, knobs[i].getWidth(), 18, juce::Justification::centred);

        const int k = key.getSelectedItemIndex(), sc = juce::jmax (0, scale.getSelectedItemIndex());
        const int masks[] = { 0xFFF, 0xAB5, 0x5AD };
        for (int n = 0; n < 12; ++n)
        {
            const bool black = keyNames[n].contains ("#");
            const int x = 20 + n * 57;
            g.setColour (n == note ? red : black ? dark : juce::Colour (0xffffe3f0));
            g.fillRoundedRectangle ((float) x, 460.0f, 53.0f, 100.0f, 5.0f);
            g.setColour (black || n == note ? juce::Colours::white : juce::Colours::black);
            g.drawText (keyNames[n], x, 532, 53, 20, juce::Justification::centred);
            if ((masks[sc] >> ((n - k + 12) % 12)) & 1)
            {
                g.setColour (n == note ? juce::Colours::white : red);
                g.fillEllipse (x + 22.0f, 518.0f, 9.0f, 9.0f);
            }
        }
    }
    // silent glass-break burst: cracks appear, then the pieces fall
    void paintOverChildren (juce::Graphics& g) override
    {
        if (shatter < 0.0f) return;
        juce::Random random (7);
        const auto o = knobs[0].getBounds().toFloat().getCentre();
        const float rings[] = { 0, 35, 90, 180, 320, 520, 900 };
        const float fall = juce::jmax (0.0f, shatter - 0.3f), alpha = juce::jmax (0.0f, 1.0f - fall / 1.1f);
        juce::Point<float> pts[7][14];
        for (int r = 0; r < 7; ++r)
            for (int i = 0; i < 14; ++i)
            {
                const float a = (i + random.nextFloat() * 0.7f) / 14.0f * juce::MathConstants<float>::twoPi;
                const float d = rings[r] * (0.8f + random.nextFloat() * 0.4f);
                pts[r][i] = o + juce::Point<float> (std::cos (a) * d, std::sin (a) * d);
            }
        for (int r = 0; r < 6; ++r)
            for (int i = 0; i < 14; ++i)
            {
                juce::Path shard;
                shard.startNewSubPath (pts[r][i]);
                shard.lineTo (pts[r + 1][i]);
                shard.lineTo (pts[r + 1][(i + 1) % 14]);
                shard.lineTo (pts[r][(i + 1) % 14]);
                shard.closeSubPath();
                const auto mid = shard.getBounds().getCentre();
                const float vx = (random.nextFloat() - 0.5f) * 260.0f, spin = (random.nextFloat() - 0.5f) * 5.0f;
                shard.applyTransform (juce::AffineTransform::rotation (spin * fall, mid.x, mid.y)
                                          .translated (vx * fall, 900.0f * fall * fall));
                g.setColour (juce::Colour (0xffffdce1).withAlpha (0.09f * alpha));
                g.fillPath (shard);
                g.setColour (juce::Colours::white.withAlpha (0.8f * alpha));
                g.strokePath (shard, juce::PathStrokeType (1.0f));
            }
    }

    void resized() override
    {
        key.setBounds (450, 14, 80, 28);
        scale.setBounds (545, 14, 155, 28);
        const int x[] = { 45, 45, 555, 555, 300 }, y[] = { 90, 214, 90, 214, 340 };
        for (int i = 0; i < 5; ++i) knobs[i].setBounds (x[i], y[i], 120, 104);
    }

private:
    using ComboLink = juce::AudioProcessorValueTreeState::ComboBoxAttachment;
    using SliderLink = juce::AudioProcessorValueTreeState::SliderAttachment;
    void timerCallback() override
    {
        const bool zero = knobs[0].getValue() <= 0.5;
        if (zero && ! wasZero) shatter = 0.0f;
        wasZero = zero;
        ++frame;
        if (shatter >= 0.0f && (shatter += 1.0f / 30.0f) > 1.5f) shatter = -1.0f;
        repaint();
    }

    float shatter = -1.0f;
    int frame = 0;
    bool wasZero = false;

    LoveTune& plugin;
    PinkLook look;
    juce::ComboBox key, scale;
    juce::Slider knobs[5];
    std::unique_ptr<ComboLink> keyLink, scaleLink;
    std::unique_ptr<SliderLink> links[5];
};

juce::AudioProcessorEditor* LoveTune::createEditor() { return new Editor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new LoveTune(); }
