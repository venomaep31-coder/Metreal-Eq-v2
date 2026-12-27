#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>

using APVTS = juce::AudioProcessorValueTreeState;
using Coef = juce::dsp::IIR::ArrayCoefficients<float>;
using Filter = juce::dsp::IIR::Filter<float>;
using Stereo = juce::dsp::ProcessorDuplicator<Filter, juce::dsp::IIR::Coefficients<float>>;

static const float bandFreq[5] = { 200, 450, 1000, 2800, 5000 };
static const char* bandName[5] = { "Mud 200", "LowMid 450", "Body 1k", "UpMid 2.8k", "Bite 5k" };

static APVTS::ParameterLayout layout()
{
    APVTS::ParameterLayout l;
    auto add = [&l](juce::String id, juce::String name, float lo, float hi, float def) {
        l.add(std::make_unique<juce::AudioParameterFloat>(juce::ParameterID{ id, 1 }, name,
              juce::NormalisableRange<float>(lo, hi, 0.1f), def));
    };
    add("in", "Input", -24, 24, 0);
    add("cut", "Low Cut", 20, 300, 80);
    for (int i = 0; i < 5; ++i) add("b" + juce::String(i), bandName[i], -12, 12, 0);
    add("shelf", "Air Shelf 12k", -12, 12, 0);
    add("dsThr", "DeEss Thresh", -60, 0, -24);
    add("dsAmt", "DeEss Amount", 0, 12, 0);
    add("air", "Exciter", 0, 100, 0);
    add("drive", "Drive", 0, 100, 0);
    add("mix", "Drive Mix", 0, 100, 100);
    add("out", "Output", -24, 24, 0);
    l.add(std::make_unique<juce::AudioParameterChoice>(juce::ParameterID{ "mode", 1 }, "Mode",
          juce::StringArray{ "Tape", "Tube", "Console", "Grit" }, 0));
    return l;
}

static float shape(int mode, float x)
{
    if (mode == 1) return (std::tanh(x + 0.3f) - std::tanh(0.3f)) / 0.915f;
    if (mode == 2) return x / (1.0f + std::abs(x));
    if (mode == 3) return juce::jlimit(-0.6f, 0.8f, x * 1.2f);
    return std::tanh(x);
}

class Editor : public juce::AudioProcessorEditor
{
public:
    Editor(juce::AudioProcessor& p, APVTS& s) : AudioProcessorEditor(p)
    {
        look.setColour(juce::Slider::rotarySliderFillColourId, juce::Colour(0xff5ec8ff));
        look.setColour(juce::Slider::rotarySliderOutlineColourId, juce::Colour(0xff293341));
        look.setColour(juce::Slider::thumbColourId, juce::Colour(0xffb8c2cc));
        setLookAndFeel(&look);
        for (auto* param : p.getParameters())
        {
            auto* rp = dynamic_cast<juce::RangedAudioParameter*>(param);
            if (rp == nullptr || rp->paramID == "mode") continue;
            auto* k = knobs.add(new juce::Slider(juce::Slider::RotaryHorizontalVerticalDrag, juce::Slider::TextBoxBelow));
            auto* t = labels.add(new juce::Label({}, rp->getName(32)));
            t->setJustificationType(juce::Justification::centred);
            addAndMakeVisible(k);
            addAndMakeVisible(t);
            links.add(new APVTS::SliderAttachment(s, rp->paramID, *k));
        }
        mode.addItemList({ "Tape", "Tube", "Console", "Grit" }, 1);
        addAndMakeVisible(mode);
        modeLink = std::make_unique<APVTS::ComboBoxAttachment>(s, "mode", mode);
        setSize(840, 430);
    }
    ~Editor() override { setLookAndFeel(nullptr); }
    void paint(juce::Graphics& g) override
    {
        g.fillAll(juce::Colour(0xff181e26));
        g.setColour(juce::Colour(0xff5ec8ff));
        g.setFont(juce::Font(juce::FontOptions(22.0f, juce::Font::bold)));
        g.drawText("METREAL EQ", 20, 10, 250, 30, juce::Justification::centredLeft);
    }
    void resized() override
    {
        mode.setBounds(getWidth() - 180, 12, 160, 26);
        for (int i = 0; i < knobs.size(); ++i)
        {
            int x = (i % 7) * 120, y = 55 + (i / 7) * 180;
            labels[i]->setBounds(x, y, 120, 20);
            knobs[i]->setBounds(x + 10, y + 22, 100, 120);
        }
    }
private:
    juce::LookAndFeel_V4 look;
    juce::OwnedArray<juce::Slider> knobs;
    juce::OwnedArray<juce::Label> labels;
    juce::OwnedArray<APVTS::SliderAttachment> links;
    juce::ComboBox mode;
    std::unique_ptr<APVTS::ComboBoxAttachment> modeLink;
};

class Metreal : public juce::AudioProcessor
{
public:
    Metreal() : AudioProcessor(BusesProperties()
                    .withInput("Input", juce::AudioChannelSet::stereo(), true)
                    .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
                state(*this, nullptr, "state", layout()) {}

    bool isBusesLayoutSupported(const BusesLayout& b) const override
    {
        auto o = b.getMainOutputChannelSet();
        return o == b.getMainInputChannelSet()
            && (o == juce::AudioChannelSet::mono() || o == juce::AudioChannelSet::stereo());
    }

    void prepareToPlay(double rate, int block) override
    {
        sr = rate;
        maxBlock = juce::jmax(1, block);
        auto ch = (juce::uint32) getTotalNumOutputChannels();
        juce::dsp::ProcessSpec spec{ sr, (juce::uint32) maxBlock, ch };
        updateEq();
        *dc.state = Coef::makeHighPass(sr, 10.0f);
        for (auto* f : { &cut, &shelf, &dc }) f->prepare(spec);
        for (auto& f : bands) f.prepare(spec);
        for (int c = 0; c < 2; ++c)
        {
            *sib[c].coefficients = Coef::makeBandPass(sr, juce::jmin(7000.0, sr * 0.4), 1.5f);
            *exLow[c].coefficients = Coef::makeHighPass(sr * 4, 6000.0f);
            *exHigh[c].coefficients = Coef::makeHighPass(sr * 4, 10000.0f);
            sib[c].reset(); exLow[c].reset(); exHigh[c].reset();
        }
        os = std::make_unique<juce::dsp::Oversampling<float>>(ch, 2,
             juce::dsp::Oversampling<float>::filterHalfBandPolyphaseIIR, true, true);
        os->initProcessing((size_t) maxBlock);
        setLatencySamples((int) os->getLatencyInSamples());
        env = 0;
    }
    void releaseResources() override {}

    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;
        juce::dsp::AudioBlock<float> all(buffer);
        for (int pos = 0; pos < buffer.getNumSamples(); pos += maxBlock)
        {
            auto block = all.getSubBlock((size_t) pos, (size_t) juce::jmin(maxBlock, buffer.getNumSamples() - pos));
            process(block);
        }
    }

    juce::AudioProcessorEditor* createEditor() override { return new Editor(*this, state); }
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "METREAL EQ"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}
    void getStateInformation(juce::MemoryBlock& d) override
    {
        if (auto xml = state.copyState().createXml()) copyXmlToBinary(*xml, d);
    }
    void setStateInformation(const void* d, int n) override
    {
        if (auto xml = getXmlFromBinary(d, n)) state.replaceState(juce::ValueTree::fromXml(*xml));
    }

private:
    float val(const juce::String& id) const { return state.getRawParameterValue(id)->load(); }
    static float db(float v) { return juce::Decibels::decibelsToGain(v); }

    void updateEq()
    {
        static const juce::String ids[5] = { "b0", "b1", "b2", "b3", "b4" };
        *cut.state = Coef::makeHighPass(sr, val("cut"));
        for (int i = 0; i < 5; ++i)
            *bands[i].state = Coef::makePeakFilter(sr, bandFreq[i], 1.0f, db(val(ids[i])));
        *shelf.state = Coef::makeHighShelf(sr, juce::jmin(12000.0, sr * 0.4), 0.707f, db(val("shelf")));
    }

    void process(juce::dsp::AudioBlock<float>& block)
    {
        const int ch = (int) block.getNumChannels(), n = (int) block.getNumSamples();
        juce::dsp::ProcessContextReplacing<float> ctx(block);
        updateEq();
        block.multiplyBy(db(val("in")));
        cut.process(ctx);
        for (auto& f : bands) f.process(ctx);
        shelf.process(ctx);

        // De-esser: dynamic cut around 7 kHz, stereo linked
        const float thr = val("dsThr"), amt = val("dsAmt");
        const float att = std::exp(-1.0f / (float) (0.001 * sr)), rel = std::exp(-1.0f / (float) (0.08 * sr));
        for (int i = 0; i < n; ++i)
        {
            float band[2] = { 0, 0 }, peak = 0;
            for (int c = 0; c < ch; ++c)
            {
                band[c] = sib[c].processSample(block.getSample(c, i));
                peak = juce::jmax(peak, std::abs(band[c]));
            }
            env = peak + (peak > env ? att : rel) * (env - peak);
            const float over = juce::jlimit(0.0f, amt, juce::Decibels::gainToDecibels(env) - thr);
            const float g = db(-over);
            for (int c = 0; c < ch; ++c) block.addSample(c, i, band[c] * (g - 1.0f));
        }

        // Drive and exciter at 4x oversampling
        auto up = os->processSamplesUp(block);
        const int mode = (int) val("mode");
        const float drive = val("drive") / 100.0f, air = val("air") / 100.0f;
        const float gain = 1.0f + drive * 7.0f;
        const float comp = 0.25f / shape(mode, gain * 0.25f);   // level match at -12 dBFS
        const float mix = val("mix") / 100.0f * juce::jmin(1.0f, drive * 10.0f);
        for (int c = 0; c < ch; ++c)
        {
            auto* d = up.getChannelPointer((size_t) c);
            for (size_t i = 0; i < up.getNumSamples(); ++i)
            {
                const float x = d[i];
                const float y = x + mix * (shape(mode, gain * x) * comp - x);
                const float h = exHigh[c].processSample(std::tanh(3.0f * exLow[c].processSample(y)));
                d[i] = y + air * 0.5f * h;
            }
        }
        os->processSamplesDown(block);
        dc.process(ctx);

        // Output trim and soft safety clip (ceiling -1 dBFS)
        const float out = db(val("out")), ceil = db(-1.0f), knee = ceil * 0.8f;
        for (int c = 0; c < ch; ++c)
        {
            auto* d = block.getChannelPointer((size_t) c);
            for (int i = 0; i < n; ++i)
            {
                float x = d[i] * out;
                const float a = std::abs(x);
                if (a > knee) x = std::copysign(knee + (ceil - knee) * std::tanh((a - knee) / (ceil - knee)), x);
                d[i] = x;
            }
        }
    }

    APVTS state;
    double sr = 44100;
    int maxBlock = 512;
    float env = 0;
    Stereo cut, shelf, dc, bands[5];
    Filter sib[2], exLow[2], exHigh[2];
    std::unique_ptr<juce::dsp::Oversampling<float>> os;
};

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Metreal(); }
