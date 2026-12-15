// CerberusFX - live guitar effects for Windows (use with the Nux Cerberus as USB audio interface)
// Chain: Drive/OD -> Mod (chorus) -> Delay -> Reverb.  All parameters editable, presets saved as .cfx files.
#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>

using namespace juce;
using APVTS = AudioProcessorValueTreeState;

static APVTS::ParameterLayout makeLayout()
{
    APVTS::ParameterLayout l;
    auto f = [&](const char* id, const char* name, float lo, float hi, float def, float skew = 1.0f)
    {
        l.add(std::make_unique<AudioParameterFloat>(ParameterID{id, 1}, name,
              NormalisableRange<float>(lo, hi, 0.01f, skew), def));
    };
    auto b = [&](const char* id, const char* name, bool def)
    {
        l.add(std::make_unique<AudioParameterBool>(ParameterID{id, 1}, name, def));
    };

    b("drv_on", "Drive On", true);
    f("drv_gain", "Drive Gain (dB)", 0.f, 40.f, 15.f);
    f("drv_tone", "Drive Tone (Hz)", 800.f, 10000.f, 4000.f, 0.4f);
    f("drv_level", "Drive Level (dB)", -24.f, 6.f, -6.f);

    b("mod_on", "Mod On", false);
    f("mod_rate", "Mod Rate (Hz)", 0.1f, 8.f, 1.2f, 0.5f);
    f("mod_depth", "Mod Depth", 0.f, 1.f, 0.4f);
    f("mod_delay", "Mod Delay (ms)", 3.f, 20.f, 7.f);
    f("mod_mix", "Mod Mix", 0.f, 1.f, 0.4f);

    b("dly_on", "Delay On", true);
    f("dly_time", "Delay Time (ms)", 20.f, 1500.f, 380.f, 0.5f);
    f("dly_fb", "Delay Feedback", 0.f, 0.95f, 0.35f);
    f("dly_tone", "Delay Tone (Hz)", 1000.f, 12000.f, 4500.f, 0.4f);
    f("dly_mix", "Delay Mix", 0.f, 1.f, 0.3f);

    b("rev_on", "Reverb On", true);
    f("rev_size", "Reverb Size", 0.f, 1.f, 0.5f);
    f("rev_damp", "Reverb Damping", 0.f, 1.f, 0.5f);
    f("rev_mix", "Reverb Mix", 0.f, 1.f, 0.25f);
    return l;
}

class FX : public AudioProcessor
{
public:
    FX() : AudioProcessor(BusesProperties().withInput("In", AudioChannelSet::stereo())
                                           .withOutput("Out", AudioChannelSet::stereo())),
           apvts(*this, nullptr, "CerberusFX", makeLayout())
    {
        for (auto* id : { "drv_on", "drv_gain", "drv_tone", "drv_level", "mod_on", "mod_rate", "mod_depth",
                          "mod_delay", "mod_mix", "dly_on", "dly_time", "dly_fb", "dly_tone", "dly_mix",
                          "rev_on", "rev_size", "rev_damp", "rev_mix" })
            p[id] = apvts.getRawParameterValue(id);
    }

    APVTS apvts;

    void prepareToPlay(double sr, int blockSize) override
    {
        sampleRate = sr;
        dsp::ProcessSpec spec{ sr, (uint32) blockSize, 2 };

        os.initProcessing((size_t) blockSize);
        os.reset();
        hp.prepare(spec); lp.prepare(spec);
        *hp.state = *dsp::IIR::Coefficients<float>::makeHighPass(sr, 100.0f);
        lastTone = -1.f;

        chorus.prepare(spec);
        delay.setMaximumDelayInSamples((int) (sr * 1.6));
        delay.prepare(spec);
        timeSm.reset(sr, 0.05);
        timeSm.setCurrentAndTargetValue((float) (p["dly_time"]->load() * 0.001 * sr));
        dlyLp[0] = dlyLp[1] = 0.f;

        reverb.setSampleRate(sr);
        reverb.reset();
    }

    void releaseResources() override {}

    void processBlock(AudioBuffer<float>& buffer, MidiBuffer&) override
    {
        ScopedNoDenormals noDenormals;
        const int n = buffer.getNumSamples();
        if (buffer.getNumChannels() < 2) return;

        // mono guitar in -> both channels
        buffer.copyFrom(1, 0, buffer, 0, 0, n);

        // ---- Drive / OD (4x oversampled to keep aliasing down) ----
        if (p["drv_on"]->load() > 0.5f)
        {
            auto block = dsp::AudioBlock<float>(buffer).getSubsetChannelBlock(0, 2);
            dsp::ProcessContextReplacing<float> ctx(block);
            hp.process(ctx);

            const float g = Decibels::decibelsToGain(p["drv_gain"]->load());
            auto up = os.processSamplesUp(block);
            for (size_t ch = 0; ch < 2; ++ch)
            {
                auto* d = up.getChannelPointer(ch);
                for (size_t i = 0; i < up.getNumSamples(); ++i)
                    d[i] = std::tanh(g * d[i]);
            }
            os.processSamplesDown(block);

            const float tone = p["drv_tone"]->load();
            if (tone != lastTone)
            {
                *lp.state = *dsp::IIR::Coefficients<float>::makeLowPass(sampleRate, tone);
                lastTone = tone;
            }
            lp.process(ctx);
            buffer.applyGain(Decibels::decibelsToGain(p["drv_level"]->load()));
        }

        // ---- Mod (chorus) ----
        if (p["mod_on"]->load() > 0.5f)
        {
            chorus.setRate(p["mod_rate"]->load());
            chorus.setDepth(p["mod_depth"]->load());
            chorus.setCentreDelay(p["mod_delay"]->load());
            chorus.setFeedback(0.f);
            chorus.setMix(p["mod_mix"]->load());
            auto block = dsp::AudioBlock<float>(buffer).getSubsetChannelBlock(0, 2);
            chorus.process(dsp::ProcessContextReplacing<float>(block));
        }

        // ---- Delay ----
        if (p["dly_on"]->load() > 0.5f)
        {
            timeSm.setTargetValue((float) (p["dly_time"]->load() * 0.001 * sampleRate));
            const float fb = p["dly_fb"]->load(), mix = p["dly_mix"]->load();
            const float a = 1.f - std::exp(-MathConstants<float>::twoPi * p["dly_tone"]->load() / (float) sampleRate);
            auto* ch0 = buffer.getWritePointer(0);
            auto* ch1 = buffer.getWritePointer(1);
            float* chans[2] = { ch0, ch1 };
            for (int i = 0; i < n; ++i)
            {
                const float t = timeSm.getNextValue();
                for (int c = 0; c < 2; ++c)
                {
                    const float in = chans[c][i];
                    const float dl = delay.popSample(c, t);
                    dlyLp[c] += a * (dl - dlyLp[c]);
                    delay.pushSample(c, in + dlyLp[c] * fb);
                    chans[c][i] = in + dlyLp[c] * mix;
                }
            }
        }

        // ---- Reverb ----
        if (p["rev_on"]->load() > 0.5f)
        {
            Reverb::Parameters rp;
            rp.roomSize = p["rev_size"]->load();
            rp.damping = p["rev_damp"]->load();
            rp.wetLevel = p["rev_mix"]->load();
            rp.dryLevel = 1.f - 0.5f * rp.wetLevel;
            rp.width = 1.f;
            reverb.setParameters(rp);
            reverb.processStereo(buffer.getWritePointer(0), buffer.getWritePointer(1), n);
        }
    }

    bool isBusesLayoutSupported(const BusesLayout& l) const override
    {
        auto out = l.getMainOutputChannelSet();
        auto in = l.getMainInputChannelSet();
        return (out == AudioChannelSet::mono() || out == AudioChannelSet::stereo())
            && (in == AudioChannelSet::mono() || in == AudioChannelSet::stereo());
    }

    const String getName() const override { return "CerberusFX"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 3.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const String getProgramName(int) override { return {}; }
    void changeProgramName(int, const String&) override {}
    bool hasEditor() const override { return false; }
    AudioProcessorEditor* createEditor() override { return nullptr; }

    void getStateInformation(MemoryBlock& dest) override
    {
        if (auto xml = apvts.copyState().createXml()) copyXmlToBinary(*xml, dest);
    }
    void setStateInformation(const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary(data, size)) apvts.replaceState(ValueTree::fromXml(*xml));
    }

private:
    double sampleRate = 44100.0;
    std::map<String, std::atomic<float>*> p;

    dsp::Oversampling<float> os { 2, 2, dsp::Oversampling<float>::filterHalfBandPolyphaseIIR };
    using Filt = dsp::ProcessorDuplicator<dsp::IIR::Filter<float>, dsp::IIR::Coefficients<float>>;
    Filt hp, lp;
    float lastTone = -1.f;

    dsp::Chorus<float> chorus;
    dsp::DelayLine<float, dsp::DelayLineInterpolationTypes::Linear> delay { 1 << 16 };
    SmoothedValue<float> timeSm;
    float dlyLp[2] = { 0.f, 0.f };
    Reverb reverb;
};

class Root : public Component
{
public:
    Root()
    {
        presetDir = File::getSpecialLocation(File::userDocumentsDirectory).getChildFile("CerberusFX");
        presetDir.createDirectory();

        deviceManager.initialise(1, 2, nullptr, true);   // restores last device
        player.setProcessor(&fx);
        deviceManager.addAudioCallback(&player);

        editor = std::make_unique<GenericAudioProcessorEditor>(fx);
        addAndMakeVisible(*editor);
        for (auto* bt : { &audioBtn, &saveBtn, &loadBtn }) addAndMakeVisible(bt);

        audioBtn.onClick = [this] {
            auto* sel = new AudioDeviceSelectorComponent(deviceManager, 1, 2, 1, 2, false, false, true, false);
            sel->setSize(520, 460);
            DialogWindow::LaunchOptions o;
            o.content.setOwned(sel);
            o.dialogTitle = "Audio Settings";
            o.componentToCentreAround = this;
            o.useNativeTitleBar = true;
            o.resizable = false;
            o.launchAsync();
        };
        saveBtn.onClick = [this] {
            chooser = std::make_unique<FileChooser>("Save preset", presetDir.getChildFile("MyPreset.cfx"), "*.cfx");
            chooser->launchAsync(FileBrowserComponent::saveMode | FileBrowserComponent::canSelectFiles
                                 | FileBrowserComponent::warnAboutOverwriting,
                [this](const FileChooser& fc) {
                    auto f = fc.getResult();
                    if (f == File()) return;
                    if (auto xml = fx.apvts.copyState().createXml())
                        xml->writeTo(f.withFileExtension("cfx"));
                });
        };
        loadBtn.onClick = [this] {
            chooser = std::make_unique<FileChooser>("Load preset", presetDir, "*.cfx");
            chooser->launchAsync(FileBrowserComponent::openMode | FileBrowserComponent::canSelectFiles,
                [this](const FileChooser& fc) {
                    auto f = fc.getResult();
                    if (! f.existsAsFile()) return;
                    if (auto xml = parseXML(f))
                        fx.apvts.replaceState(ValueTree::fromXml(*xml));
                });
        };
        setSize(520, 820);
    }

    ~Root() override
    {
        deviceManager.removeAudioCallback(&player);
        player.setProcessor(nullptr);
        editor = nullptr;
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced(6);
        auto top = r.removeFromTop(32);
        const int w = top.getWidth() / 3;
        audioBtn.setBounds(top.removeFromLeft(w).reduced(2));
        saveBtn.setBounds(top.removeFromLeft(w).reduced(2));
        loadBtn.setBounds(top.reduced(2));
        editor->setBounds(r);
    }

private:
    FX fx;
    AudioDeviceManager deviceManager;
    AudioProcessorPlayer player;
    std::unique_ptr<GenericAudioProcessorEditor> editor;
    TextButton audioBtn { "Audio Settings" }, saveBtn { "Save Preset" }, loadBtn { "Load Preset" };
    std::unique_ptr<FileChooser> chooser;
    File presetDir;
};

class CerberusFXApp : public JUCEApplication
{
public:
    const String getApplicationName() override { return "CerberusFX"; }
    const String getApplicationVersion() override { return "0.1.0"; }
    void initialise(const String&) override { win = std::make_unique<Win>(); }
    void shutdown() override { win = nullptr; }

private:
    struct Win : DocumentWindow
    {
        Win() : DocumentWindow("CerberusFX", Colours::darkgrey, allButtons)
        {
            setUsingNativeTitleBar(true);
            setContentOwned(new Root(), true);
            setResizable(true, true);
            centreWithSize(getWidth(), getHeight());
            setVisible(true);
        }
        void closeButtonPressed() override { JUCEApplication::getInstance()->systemRequestedQuit(); }
    };
    std::unique_ptr<Win> win;
};

START_JUCE_APPLICATION(CerberusFXApp)
