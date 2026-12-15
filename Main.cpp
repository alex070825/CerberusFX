// CerberusFX v2 - live guitar effects for Windows (use with the Nux Cerberus as USB audio interface)
// Chain: DRIVE -> MOD -> DELAY -> REVERB. Each slot has selectable types and 5 knobs that relabel per type.
#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>

using namespace juce;
using APVTS = AudioProcessorValueTreeState;

//==============================================================================
// Effect type tables (names + knob labels; an empty label hides that knob)
struct TypeDef  { const char* name; const char* k[5]; };
struct SlotInfo { const char* id; const char* title; uint32 colour; const TypeDef* types; int numTypes; };

static const TypeDef driveTypes[] = {
    { "Overdrive",   { "Drive", "Tone", "Level", "Tight", "Mix" } },
    { "Blues Drive", { "Drive", "Tone", "Level", "Tight", "Mix" } },
    { "Fuzz",        { "Fuzz",  "Tone", "Level", "Tight", "Mix" } },
    { "Distortion",  { "Gain",  "Tone", "Level", "Tight", "Mix" } },
    { "Metal",       { "Gain",  "Tone", "Level", "Tight", "Mix" } },
    { "Clean Boost", { "Boost", "Tone", "Level", "Tight", "Mix" } } };

static const TypeDef modTypes[] = {
    { "Chorus",  { "Rate", "Depth", "Delay",  "Mix",      "" } },
    { "Phaser",  { "Rate", "Depth", "Center", "Feedback", "Mix" } },
    { "Flanger", { "Rate", "Depth", "Manual", "Feedback", "Mix" } },
    { "Tremolo", { "Rate", "Depth", "Shape",  "Stereo",   "" } },
    { "Vibrato", { "Rate", "Depth", "",       "",         "" } } };

static const TypeDef delayTypes[] = {
    { "Digital",   { "Time", "Repeats", "Tone", "Mix", "" } },
    { "Analog",    { "Time", "Repeats", "Tone", "Mix", "Wobble" } },
    { "Tape Echo", { "Time", "Repeats", "Tone", "Mix", "Wow" } },
    { "Ping-Pong", { "Time", "Repeats", "Tone", "Mix", "" } },
    { "Slapback",  { "Time", "Repeats", "Tone", "Mix", "" } },
    { "Modulated", { "Time", "Repeats", "Tone", "Mix", "Mod" } } };

static const TypeDef reverbTypes[] = {
    { "Room",      { "Decay", "Size", "Damping", "Pre-Delay", "Mix" } },
    { "Hall",      { "Decay", "Size", "Damping", "Pre-Delay", "Mix" } },
    { "Plate",     { "Decay", "Size", "Damping", "Pre-Delay", "Mix" } },
    { "Cathedral", { "Decay", "Size", "Damping", "Pre-Delay", "Mix" } },
    { "Ambience",  { "Decay", "Size", "Damping", "Pre-Delay", "Mix" } },
    { "Dream",     { "Decay", "Size", "Damping", "Pre-Delay", "Mix" } } };

static const SlotInfo slots[4] = {
    { "drv", "DRIVE",  0xfff59e0b, driveTypes,  6 },
    { "mod", "MOD",    0xffa78bfa, modTypes,    5 },
    { "dly", "DELAY",  0xff2dd4bf, delayTypes,  6 },
    { "rev", "REVERB", 0xff60a5fa, reverbTypes, 6 } };

static APVTS::ParameterLayout makeLayout()
{
    APVTS::ParameterLayout l;
    auto pct = AudioParameterFloatAttributes()
        .withStringFromValueFunction([](float v, int) { return String(roundToInt(v * 100.f)) + "%"; })
        .withValueFromStringFunction([](const String& s) { return s.getFloatValue() / 100.f; });

    for (auto& s : slots)
    {
        const String id(s.id), title(s.title);
        l.add(std::make_unique<AudioParameterBool>(ParameterID{ id + "_on", 1 }, title + " On", false));
        StringArray names;
        for (int i = 0; i < s.numTypes; ++i) names.add(s.types[i].name);
        l.add(std::make_unique<AudioParameterChoice>(ParameterID{ id + "_type", 1 }, title + " Type", names, 0));
        for (int k = 0; k < 5; ++k)
            l.add(std::make_unique<AudioParameterFloat>(ParameterID{ id + "_k" + String(k), 1 },
                  title + " Knob " + String(k + 1), NormalisableRange<float>(0.f, 1.f, 0.001f), 0.5f, pct));
    }
    l.add(std::make_unique<AudioParameterFloat>(ParameterID{ "in_gain", 1 }, "Input",
          NormalisableRange<float>(0.f, 1.f, 0.001f), 0.5f, pct));
    l.add(std::make_unique<AudioParameterFloat>(ParameterID{ "out_gain", 1 }, "Output",
          NormalisableRange<float>(0.f, 1.f, 0.001f), 0.714f, pct));
    return l;
}

//==============================================================================
// Waveshapers for the Drive slot (run 4x oversampled)
static inline float shapeSample(int type, float x)
{
    switch (type)
    {
        case 0:  return std::tanh(x);                                               // Overdrive
        case 1:  return x >= 0.f ? std::tanh(x) : 0.85f * std::tanh(1.4f * x);      // Blues (asymmetric)
        case 2:  return 0.9f * (std::tanh(2.5f * x + 0.35f) - 0.3364f);             // Fuzz (biased)
        case 3:  { float y = jlimit(-1.f, 1.f, x); return y * (1.5f - 0.5f * y * y); } // Distortion
        case 4:  return std::tanh(3.f * std::tanh(x));                              // Metal (2 stages)
        default: return 2.f * std::tanh(0.5f * x);                                  // Clean boost
    }
}

//==============================================================================
// 8-line feedback delay network reverb with input diffusion, damping and modulation
struct FDN
{
    static constexpr int N = 8;
    double sr = 48000.0;
    int mask = 0, preMask = 0, preW = 0;
    std::vector<float> line[N], pre;
    int w[N] {};
    float lp[N] {}, ph[N] {};

    struct AP
    {
        std::vector<float> b; int i = 0; float g = 0.6f;
        void init(int len) { b.assign((size_t) jmax(1, len), 0.f); i = 0; }
        float run(float x)
        {
            const float d = b[(size_t) i], v = x + g * d, y = -g * v + d;
            b[(size_t) i] = v;
            if (++i >= (int) b.size()) i = 0;
            return y;
        }
    } ap[4];

    void prepare(double s)
    {
        sr = s;
        const int sz = nextPowerOfTwo((int) (0.40 * sr));
        mask = sz - 1;
        for (auto& l : line) l.assign((size_t) sz, 0.f);
        const int ps = nextPowerOfTwo((int) (0.25 * sr));
        pre.assign((size_t) ps, 0.f); preMask = ps - 1; preW = 0;
        const int apLen[4] = { 142, 107, 379, 277 };
        for (int j = 0; j < 4; ++j) ap[j].init((int) (apLen[j] * sr / 48000.0));
        for (int i = 0; i < N; ++i) { w[i] = 0; lp[i] = 0.f; ph[i] = (float) i * 0.8f; }
    }

    struct Type { float rtLo, rtHi, size, mod, dampBias; };

    void process(float* L, float* R, int n, int type, float decayK, float sizeK, float dampK, float preK, float mix)
    {
        static const Type types[] = {
            { 0.15f, 1.8f,  0.5f,  0.3f,  0.f },     // Room
            { 0.8f,  7.f,   1.0f,  0.6f,  0.f },     // Hall
            { 0.4f,  4.5f,  0.75f, 0.4f, -0.15f },   // Plate (brighter)
            { 3.f,   16.f,  1.5f,  0.7f,  0.f },     // Cathedral
            { 0.08f, 0.9f,  0.3f,  0.2f,  0.f },     // Ambience
            { 2.f,   12.f,  1.2f,  3.5f,  0.f } };   // Dream (heavy modulation)
        static const float baseMs[N] = { 31.3f, 37.7f, 43.9f, 51.1f, 58.3f, 66.7f, 74.9f, 83.1f };
        static const float inSign[N] = { 1.f, -1.f, 1.f, -1.f, 1.f, -1.f, 1.f, -1.f };

        const Type& t = types[jlimit(0, 5, type)];
        const float fs = (float) sr;
        const float rt = t.rtLo * std::pow(t.rtHi / t.rtLo, decayK);
        const float scale = t.size * (0.6f + 0.8f * sizeK);
        float len[N], g[N];
        for (int i = 0; i < N; ++i)
        {
            len[i] = baseMs[i] * 0.001f * fs * scale;
            g[i] = std::pow(10.f, -3.f * (len[i] / fs) / rt);
        }
        const float damp = jlimit(0.f, 0.97f, 0.05f + 0.85f * dampK + t.dampBias);
        const int preS = jlimit(1, preMask, (int) (preK * 0.15f * fs));
        const float rate = MathConstants<float>::twoPi * 0.25f / fs;
        const float szF = (float) (mask + 1);

        for (int s = 0; s < n; ++s)
        {
            const float l = L[s], r = R[s];
            pre[(size_t) preW] = 0.5f * (l + r);
            float x = pre[(size_t) ((preW - preS) & preMask)];
            preW = (preW + 1) & preMask;
            for (auto& a : ap) x = a.run(x);

            float d[N], v[N];
            for (int i = 0; i < N; ++i)
            {
                float p = (float) w[i] - len[i] - t.mod * std::sin(ph[i]);
                ph[i] += rate * (1.f + 0.13f * (float) i);
                if (ph[i] > MathConstants<float>::twoPi) ph[i] -= MathConstants<float>::twoPi;
                while (p < 0.f) p += szF;
                const int i0 = (int) p;
                const float fr = p - (float) i0;
                const float a = line[i][(size_t) (i0 & mask)], b = line[i][(size_t) ((i0 + 1) & mask)];
                const float raw = a + fr * (b - a);
                lp[i] = damp * lp[i] + (1.f - damp) * raw;
                d[i] = lp[i];
                v[i] = d[i] * g[i];
            }
            for (int h = 1; h < N; h <<= 1)
                for (int i = 0; i < N; i += h * 2)
                    for (int j = i; j < i + h; ++j) { const float a = v[j], b = v[j + h]; v[j] = a + b; v[j + h] = a - b; }
            for (int i = 0; i < N; ++i)
            {
                line[i][(size_t) w[i]] = x * 0.3f * inSign[i] + v[i] * 0.35355339f;
                w[i] = (w[i] + 1) & mask;
            }
            const float wetL = 0.35f * (d[0] + d[2] + d[4] + d[6]);
            const float wetR = 0.35f * (d[1] + d[3] + d[5] + d[7]);
            L[s] = l * (1.f - 0.3f * mix) + wetL * mix;
            R[s] = r * (1.f - 0.3f * mix) + wetR * mix;
        }
    }
};

//==============================================================================
class FX : public AudioProcessor
{
public:
    FX() : AudioProcessor(BusesProperties().withInput("In", AudioChannelSet::stereo())
                                           .withOutput("Out", AudioChannelSet::stereo())),
           apvts(*this, nullptr, "CerberusFX2", makeLayout())
    {
        for (int s = 0; s < 4; ++s)
        {
            const String id(slots[s].id);
            sp[s].on = apvts.getRawParameterValue(id + "_on");
            sp[s].type = apvts.getRawParameterValue(id + "_type");
            for (int k = 0; k < 5; ++k) sp[s].k[k] = apvts.getRawParameterValue(id + "_k" + String(k));
        }
        inG = apvts.getRawParameterValue("in_gain");
        outG = apvts.getRawParameterValue("out_gain");
    }

    APVTS apvts;
    std::atomic<float> inPeak { 0.f }, outPeak { 0.f };

    void prepareToPlay(double rate, int blockSize) override
    {
        sr = rate;
        maxBlock = jmax(blockSize, 2048);
        dsp::ProcessSpec spec { rate, (uint32) maxBlock, 2 };

        os.initProcessing((size_t) maxBlock); os.reset();
        hp.prepare(spec); lp.prepare(spec); dc.prepare(spec);
        *dc.state = *dsp::IIR::Coefficients<float>::makeHighPass(rate, 18.0f);
        lastHp = lastLp = -1.f;
        dryBuf.setSize(2, maxBlock);

        chorus.prepare(spec); flanger.prepare(spec); phaser.prepare(spec);
        chorus.reset(); flanger.reset(); phaser.reset();
        trPh = 0.f;

        delay.setMaximumDelayInSamples((int) (rate * 2.0) + 8);
        delay.prepare(spec); delay.reset();
        timeSm.reset(rate, 0.08);
        timeSm.setCurrentAndTargetValue((float) (0.3 * rate));
        for (int c = 0; c < 2; ++c) lpS[c] = hpS[c] = 0.f;
        lfoPh = flutPh = 0.f;

        reverb.prepare(rate);
        lastIn = lastOut = 1.f;
    }

    void releaseResources() override {}

    void processBlock(AudioBuffer<float>& buffer, MidiBuffer&) override
    {
        ScopedNoDenormals noDenormals;
        if (buffer.getNumChannels() < 2) return;
        const int n = buffer.getNumSamples();
        for (int pos = 0; pos < n; pos += maxBlock)
        {
            AudioBuffer<float> sub(buffer.getArrayOfWritePointers(), 2, pos, jmin(maxBlock, n - pos));
            processChunk(sub);
        }
    }

    bool isBusesLayoutSupported(const BusesLayout& l) const override
    {
        auto out = l.getMainOutputChannelSet(), in = l.getMainInputChannelSet();
        return (out == AudioChannelSet::mono() || out == AudioChannelSet::stereo())
            && (in == AudioChannelSet::mono() || in == AudioChannelSet::stereo());
    }

    const String getName() const override { return "CerberusFX"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 4.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const String getProgramName(int) override { return {}; }
    void changeProgramName(int, const String&) override {}
    bool hasEditor() const override { return false; }
    AudioProcessorEditor* createEditor() override { return nullptr; }
    void getStateInformation(MemoryBlock& d) override { if (auto x = apvts.copyState().createXml()) copyXmlToBinary(*x, d); }
    void setStateInformation(const void* data, int size) override
    {
        if (auto x = getXmlFromBinary(data, size)) apvts.replaceState(ValueTree::fromXml(*x));
    }

private:
    struct SP { std::atomic<float>* on; std::atomic<float>* type; std::atomic<float>* k[5]; } sp[4];
    std::atomic<float>* inG = nullptr;
    std::atomic<float>* outG = nullptr;
    double sr = 48000.0;
    int maxBlock = 2048;
    float lastIn = 1.f, lastOut = 1.f;

    // drive
    dsp::Oversampling<float> os { 2, 2, dsp::Oversampling<float>::filterHalfBandPolyphaseIIR };
    using Filt = dsp::ProcessorDuplicator<dsp::IIR::Filter<float>, dsp::IIR::Coefficients<float>>;
    Filt hp, lp, dc;
    float lastHp = -1.f, lastLp = -1.f;
    AudioBuffer<float> dryBuf;
    // mod
    dsp::Chorus<float> chorus, flanger;
    dsp::Phaser<float> phaser;
    float trPh = 0.f;
    // delay
    dsp::DelayLine<float, dsp::DelayLineInterpolationTypes::Lagrange3rd> delay { 1 << 16 };
    SmoothedValue<float> timeSm;
    float lpS[2] {}, hpS[2] {}, lfoPh = 0.f, flutPh = 0.f;
    // reverb
    FDN reverb;

    float K(int s, int k) const { return sp[s].k[k]->load(); }

    void processChunk(AudioBuffer<float>& b)
    {
        const int n = b.getNumSamples();
        b.copyFrom(1, 0, b, 0, 0, n);   // mono guitar -> both channels

        const float gi = Decibels::decibelsToGain(-18.f + 36.f * inG->load());
        b.applyGainRamp(0, n, lastIn, gi); b.applyGainRamp(1, 0, n, lastIn, gi); lastIn = gi;
        inPeak.store(jmax(inPeak.load(), b.getMagnitude(0, 0, n)));

        if (sp[0].on->load() > 0.5f) processDrive(b);
        if (sp[1].on->load() > 0.5f) processMod(b);
        if (sp[2].on->load() > 0.5f) processDelay(b);
        if (sp[3].on->load() > 0.5f)
            reverb.process(b.getWritePointer(0), b.getWritePointer(1), n, (int) sp[3].type->load(),
                           K(3, 0), K(3, 1), K(3, 2), K(3, 3), K(3, 4));

        const float go = Decibels::decibelsToGain(-30.f + 42.f * outG->load());
        b.applyGainRamp(0, n, lastOut, go); b.applyGainRamp(1, 0, n, lastOut, go); lastOut = go;
        outPeak.store(jmax(outPeak.load(), b.getMagnitude(0, 0, n)));
    }

    void processDrive(AudioBuffer<float>& b)
    {
        static const float hpBase[] = { 300.f, 110.f, 70.f, 160.f, 420.f, 60.f };
        static const float maxDb[]  = { 36.f, 32.f, 34.f, 40.f, 46.f, 22.f };
        const int type = jlimit(0, 5, (int) sp[0].type->load());
        const float kD = K(0, 0), kT = K(0, 1), kL = K(0, 2), kTight = K(0, 3), kMix = K(0, 4);
        const int n = b.getNumSamples();
        const bool useMix = kMix < 0.995f;
        if (useMix) { dryBuf.copyFrom(0, 0, b, 0, 0, n); dryBuf.copyFrom(1, 0, b, 1, 0, n); }

        const float hpF = jlimit(30.f, 1500.f, hpBase[type] * (0.4f + 2.2f * kTight));
        if (std::abs(hpF - lastHp) > 1.f) { *hp.state = *dsp::IIR::Coefficients<float>::makeHighPass(sr, hpF); lastHp = hpF; }
        const float lpF = jlimit(300.f, (float) (0.45 * sr), 500.f * std::pow(18.f, kT));
        if (std::abs(lpF - lastLp) > 1.f) { *lp.state = *dsp::IIR::Coefficients<float>::makeLowPass(sr, lpF); lastLp = lpF; }

        auto block = dsp::AudioBlock<float>(b).getSubsetChannelBlock(0, 2);
        dsp::ProcessContextReplacing<float> ctx(block);
        hp.process(ctx);
        const float g = Decibels::decibelsToGain(6.f + kD * maxDb[type]);
        auto up = os.processSamplesUp(block);
        for (size_t ch = 0; ch < 2; ++ch)
        {
            auto* d = up.getChannelPointer(ch);
            for (size_t i = 0; i < up.getNumSamples(); ++i) d[i] = shapeSample(type, g * d[i]);
        }
        os.processSamplesDown(block);
        lp.process(ctx);
        dc.process(ctx);
        b.applyGain(Decibels::decibelsToGain(-24.f + 30.f * kL));

        if (useMix)
        {
            b.applyGain(kMix);
            b.addFrom(0, 0, dryBuf, 0, 0, n, 1.f - kMix);
            b.addFrom(1, 0, dryBuf, 1, 0, n, 1.f - kMix);
        }
    }

    void processMod(AudioBuffer<float>& b)
    {
        const int type = jlimit(0, 4, (int) sp[1].type->load());
        float k[5]; for (int i = 0; i < 5; ++i) k[i] = K(1, i);
        auto block = dsp::AudioBlock<float>(b).getSubsetChannelBlock(0, 2);
        dsp::ProcessContextReplacing<float> ctx(block);

        switch (type)
        {
            case 0:
                chorus.setRate(0.1f + 7.9f * k[0] * k[0]); chorus.setDepth(k[1]);
                chorus.setCentreDelay(5.f + 20.f * k[2]); chorus.setFeedback(0.f); chorus.setMix(k[3]);
                chorus.process(ctx); break;
            case 1:
                phaser.setRate(0.05f + 6.f * k[0] * k[0]); phaser.setDepth(k[1]);
                phaser.setCentreFrequency(200.f + 3800.f * k[2] * k[2]);
                phaser.setFeedback(jlimit(-0.95f, 0.95f, -0.95f + 1.9f * k[3])); phaser.setMix(k[4]);
                phaser.process(ctx); break;
            case 2:
                flanger.setRate(0.05f + 4.f * k[0] * k[0]); flanger.setDepth(k[1]);
                flanger.setCentreDelay(1.f + 7.f * k[2]);
                flanger.setFeedback(jlimit(-0.9f, 0.9f, -0.9f + 1.8f * k[3])); flanger.setMix(k[4]);
                flanger.process(ctx); break;
            case 3:
            {
                const float rate = 0.5f + 11.5f * k[0] * k[0], depth = k[1];
                const float shapeG = 1.f + k[2] * 10.f, norm = std::tanh(shapeG);
                const float off = k[3] * MathConstants<float>::pi;
                const float inc = MathConstants<float>::twoPi * rate / (float) sr;
                auto* L = b.getWritePointer(0); auto* R = b.getWritePointer(1);
                for (int i = 0; i < b.getNumSamples(); ++i)
                {
                    const float s0 = std::tanh(std::sin(trPh) * shapeG) / norm;
                    const float s1 = std::tanh(std::sin(trPh + off) * shapeG) / norm;
                    L[i] *= 1.f - depth * 0.5f * (1.f - s0);
                    R[i] *= 1.f - depth * 0.5f * (1.f - s1);
                    trPh += inc; if (trPh > MathConstants<float>::twoPi) trPh -= MathConstants<float>::twoPi;
                }
                break;
            }
            default:
                flanger.setRate(0.5f + 8.f * k[0]); flanger.setDepth(k[1]);
                flanger.setCentreDelay(4.f); flanger.setFeedback(0.f); flanger.setMix(1.f);
                flanger.process(ctx); break;
        }
    }

    void processDelay(AudioBuffer<float>& b)
    {
        static const float tLo[]    = { 30.f, 60.f, 60.f, 60.f, 30.f, 40.f };
        static const float tHi[]    = { 1200.f, 700.f, 900.f, 1000.f, 180.f, 800.f };
        static const float satA[]   = { 0.f, 1.6f, 1.3f, 0.f, 0.f, 0.f };
        static const float fbMax[]  = { 0.92f, 0.9f, 0.92f, 0.92f, 0.35f, 0.9f };
        static const float toneCap[] = { 12000.f, 5000.f, 7000.f, 12000.f, 12000.f, 10000.f };

        const int type = jlimit(0, 5, (int) sp[2].type->load());
        const float fs = (float) sr;
        timeSm.setTargetValue(tLo[type] * std::pow(tHi[type] / tLo[type], K(2, 0)) * 0.001f * fs);
        const float fb = K(2, 1) * fbMax[type];
        const float tone = jmin(600.f * std::pow(16.f, K(2, 2)), toneCap[type]);
        const float a = 1.f - std::exp(-MathConstants<float>::twoPi * tone / fs);
        const float hpA = (type == 1 || type == 2) ? 1.f - std::exp(-MathConstants<float>::twoPi * 110.f / fs) : 0.f;
        const float sat = satA[type];
        const float mix = K(2, 3);
        const bool modded = (type == 1 || type == 2 || type == 5);
        const float modDepth = modded ? K(2, 4) * (type == 2 ? 0.0035f : type == 1 ? 0.003f : 0.004f) * fs : 0.f;
        const float modRate = type == 2 ? 0.6f : type == 1 ? 0.9f : 1.2f;
        const bool pingpong = (type == 3);
        const float twoPi = MathConstants<float>::twoPi;

        auto* L = b.getWritePointer(0); auto* R = b.getWritePointer(1);
        for (int i = 0; i < b.getNumSamples(); ++i)
        {
            const float t = timeSm.getNextValue();
            lfoPh += twoPi * modRate / fs;  if (lfoPh > twoPi) lfoPh -= twoPi;
            flutPh += twoPi * 6.5f / fs;    if (flutPh > twoPi) flutPh -= twoPi;
            const float m = modDepth * (std::sin(lfoPh) + (type == 2 ? 0.2f * std::sin(flutPh) : 0.f));
            const float td = jmax(4.f, t + m);

            const float in0 = L[i], in1 = R[i];
            const float d0 = delay.popSample(0, td), d1 = delay.popSample(1, td);

            auto proc = [&](float x, int c)
            {
                lpS[c] += a * (x - lpS[c]);
                float y = lpS[c];
                if (hpA > 0.f) { hpS[c] += hpA * (y - hpS[c]); y -= hpS[c]; }
                if (sat > 0.f) y = std::tanh(sat * y) / sat;
                return y;
            };
            const float f0 = proc(d0, 0), f1 = proc(d1, 1);

            if (pingpong) { delay.pushSample(0, 0.5f * (in0 + in1) + f1 * fb); delay.pushSample(1, f0 * fb); }
            else          { delay.pushSample(0, in0 + f0 * fb);                delay.pushSample(1, in1 + f1 * fb); }

            L[i] = in0 + f0 * mix;
            R[i] = in1 + f1 * mix;
        }
    }
};

//==============================================================================
// Look & feel: dark theme, arc knobs, pill switches
struct LnF : LookAndFeel_V4
{
    LnF()
    {
        setColour(ComboBox::backgroundColourId, Colour(0xff2b303b));
        setColour(ComboBox::textColourId, Colours::white);
        setColour(ComboBox::outlineColourId, Colour(0xff3a404c));
        setColour(ComboBox::arrowColourId, Colour(0xffb8c0cc));
        setColour(PopupMenu::backgroundColourId, Colour(0xff1e222b));
        setColour(PopupMenu::textColourId, Colours::white);
        setColour(PopupMenu::highlightedBackgroundColourId, Colour(0xff3a404c));
        setColour(PopupMenu::headerTextColourId, Colour(0xff8a93a3));
        setColour(TextButton::buttonColourId, Colour(0xff2b303b));
        setColour(TextButton::textColourOffId, Colours::white);
        setColour(Label::textColourId, Colours::white);
        setColour(Slider::textBoxTextColourId, Colours::white);
        setColour(Slider::textBoxOutlineColourId, Colours::transparentBlack);
        setColour(Slider::textBoxBackgroundColourId, Colours::transparentBlack);
        setColour(TextEditor::backgroundColourId, Colour(0xff2b303b));
        setColour(TextEditor::textColourId, Colours::white);
    }

    void drawRotarySlider(Graphics& g, int x, int y, int w, int h, float pos, float a0, float a1, Slider& s) override
    {
        auto bounds = Rectangle<float>((float) x, (float) y, (float) w, (float) h).reduced(4.f);
        const float radius = jmin(bounds.getWidth(), bounds.getHeight()) * 0.5f;
        const auto c = bounds.getCentre();
        const float lw = 5.f, arcR = radius - lw * 0.5f;
        const float ang = a0 + pos * (a1 - a0);

        Path track; track.addCentredArc(c.x, c.y, arcR, arcR, 0.f, a0, a1, true);
        g.setColour(Colour(0xff343a46));
        g.strokePath(track, PathStrokeType(lw, PathStrokeType::curved, PathStrokeType::rounded));

        Path val; val.addCentredArc(c.x, c.y, arcR, arcR, 0.f, a0, ang, true);
        g.setColour(s.findColour(Slider::rotarySliderFillColourId));
        g.strokePath(val, PathStrokeType(lw, PathStrokeType::curved, PathStrokeType::rounded));

        const float br = radius * 0.62f;
        g.setColour(Colour(0xff2b303b)); g.fillEllipse(c.x - br, c.y - br, br * 2.f, br * 2.f);
        Path p; p.addRoundedRectangle(-1.5f, -br * 0.95f, 3.f, br * 0.55f, 1.5f);
        p.applyTransform(AffineTransform::rotation(ang).translated(c.x, c.y));
        g.setColour(Colours::white); g.fillPath(p);
    }

    void drawToggleButton(Graphics& g, ToggleButton& b, bool, bool) override
    {
        auto r = b.getLocalBounds().toFloat().reduced(1.f);
        const bool on = b.getToggleState();
        g.setColour(on ? b.findColour(ToggleButton::tickColourId) : Colour(0xff3a404c));
        g.fillRoundedRectangle(r, r.getHeight() * 0.5f);
        g.setColour(on ? Colours::black : Colour(0xffb8c0cc));
        g.setFont(FontOptions(14.f, Font::bold));
        g.drawText(on ? "ON" : "OFF", r.toNearestInt(), Justification::centred);
    }
};

struct Knob : Component
{
    Slider s { Slider::RotaryHorizontalVerticalDrag, Slider::TextBoxBelow };
    Label name;
    std::unique_ptr<APVTS::SliderAttachment> att;

    Knob(APVTS& a, const String& pid, Colour accent)
    {
        s.setTextBoxStyle(Slider::TextBoxBelow, false, 70, 18);
        s.setColour(Slider::rotarySliderFillColourId, accent);
        s.setRotaryParameters(MathConstants<float>::pi * 1.2f, MathConstants<float>::pi * 2.8f, true);
        name.setJustificationType(Justification::centred);
        name.setFont(Font(FontOptions(13.f, Font::bold)));
        name.setColour(Label::textColourId, Colour(0xffb8c0cc));
        addAndMakeVisible(s); addAndMakeVisible(name);
        att = std::make_unique<APVTS::SliderAttachment>(a, pid, s);
    }
    void setLabel(const String& t) { name.setText(t, dontSendNotification); setVisible(t.isNotEmpty()); }
    void resized() override { auto r = getLocalBounds(); name.setBounds(r.removeFromTop(20)); s.setBounds(r); }
};

class SlotPanel : public Component
{
public:
    SlotPanel(APVTS& a, int idx) : info(slots[idx]), accent(info.colour)
    {
        const String id(info.id);
        title.setText(info.title, dontSendNotification);
        title.setFont(Font(FontOptions(20.f, Font::bold)));
        title.setColour(Label::textColourId, accent);
        addAndMakeVisible(title);

        for (int i = 0; i < info.numTypes; ++i) typeBox.addItem(info.types[i].name, i + 1);
        addAndMakeVisible(typeBox);
        typeAtt = std::make_unique<APVTS::ComboBoxAttachment>(a, id + "_type", typeBox);

        power.setColour(ToggleButton::tickColourId, accent);
        addAndMakeVisible(power);
        powerAtt = std::make_unique<APVTS::ButtonAttachment>(a, id + "_on", power);

        for (int k = 0; k < 5; ++k)
        {
            knobs[k] = std::make_unique<Knob>(a, id + "_k" + String(k), accent);
            addAndMakeVisible(*knobs[k]);
        }
        typeBox.onChange = [this] { relabel(); };
        relabel();
    }

    void relabel()
    {
        const int t = jlimit(0, info.numTypes - 1, typeBox.getSelectedItemIndex());
        for (int k = 0; k < 5; ++k) knobs[k]->setLabel(info.types[t].k[k]);
        resized();
    }

    void paint(Graphics& g) override
    {
        auto r = getLocalBounds().toFloat();
        g.setColour(Colour(0xff1e222b)); g.fillRoundedRectangle(r, 12.f);
        g.setColour(power.getToggleState() ? accent : Colour(0xff3a404c));
        g.fillRoundedRectangle(r.removeFromLeft(6.f), 3.f);
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced(16, 12);
        auto left = r.removeFromLeft(190);
        title.setBounds(left.removeFromTop(30));
        left.removeFromTop(6);
        typeBox.setBounds(left.removeFromTop(32));
        left.removeFromTop(10);
        power.setBounds(left.removeFromTop(30).removeFromLeft(84));
        r.removeFromLeft(10);
        const int cell = r.getWidth() / 5;
        for (int k = 0; k < 5; ++k) knobs[k]->setBounds(r.removeFromLeft(cell));
    }

private:
    const SlotInfo& info;
    Colour accent;
    Label title;
    ComboBox typeBox;
    ToggleButton power;
    std::unique_ptr<Knob> knobs[5];
    std::unique_ptr<APVTS::ComboBoxAttachment> typeAtt;
    std::unique_ptr<APVTS::ButtonAttachment> powerAtt;
};

struct Meter : Component
{
    float level = 0.f;
    void paint(Graphics& g) override
    {
        auto r = getLocalBounds().toFloat();
        g.setColour(Colour(0xff2b303b)); g.fillRoundedRectangle(r, 4.f);
        const float db = Decibels::gainToDecibels(level, -60.f);
        const float f = jlimit(0.f, 1.f, (db + 60.f) / 60.f);
        g.setColour(db > -3.f ? Colour(0xffef4444) : db > -12.f ? Colour(0xfffacc15) : Colour(0xff22c55e));
        g.fillRoundedRectangle(r.withWidth(jmax(0.f, r.getWidth() * f)), 4.f);
    }
};

//==============================================================================
using PV = std::vector<std::pair<String, float>>;

static void addSlot(PV& v, const char* id, int type, float a, float b, float c, float d, float e)
{
    const String s(id);
    v.push_back({ s + "_on", 1.f });
    v.push_back({ s + "_type", (float) type });
    const float k[5] = { a, b, c, d, e };
    for (int i = 0; i < 5; ++i) v.push_back({ s + "_k" + String(i), k[i] });
}

static std::vector<std::pair<String, PV>> makeFactory()
{
    std::vector<std::pair<String, PV>> f;
    PV p;
    addSlot(p, "mod", 0, .25f, .45f, .4f, .35f, .5f); addSlot(p, "dly", 5, .4f, .3f, .5f, .25f, .3f);
    addSlot(p, "rev", 5, .6f, .6f, .4f, .15f, .35f); f.push_back({ "Clean + Ambient", p }); p.clear();
    addSlot(p, "drv", 0, .5f, .5f, .6f, .35f, 1.f); addSlot(p, "dly", 4, .3f, .2f, .5f, .2f, .5f);
    addSlot(p, "rev", 0, .35f, .5f, .5f, .1f, .15f); f.push_back({ "Crunch Rhythm", p }); p.clear();
    addSlot(p, "drv", 1, .55f, .45f, .65f, .2f, 1.f); addSlot(p, "dly", 1, .45f, .35f, .4f, .3f, .3f);
    addSlot(p, "rev", 2, .45f, .6f, .4f, .15f, .25f); f.push_back({ "Blues Lead", p }); p.clear();
    addSlot(p, "drv", 4, .7f, .55f, .55f, .8f, 1.f); addSlot(p, "rev", 4, .4f, .5f, .5f, 0.f, .12f);
    f.push_back({ "Tight Metal", p }); p.clear();
    addSlot(p, "drv", 0, .6f, .5f, .6f, .2f, 1.f); addSlot(p, "dly", 2, .5f, .45f, .4f, .3f, .35f);
    addSlot(p, "rev", 1, .5f, .6f, .5f, .15f, .25f); f.push_back({ "Tape Echo Lead", p }); p.clear();
    addSlot(p, "mod", 3, .5f, .6f, .3f, .3f, .5f); addSlot(p, "rev", 1, .45f, .5f, .45f, .1f, .3f);
    f.push_back({ "Surf Tremolo", p });
    return f;
}

class Root : public Component, private Timer
{
public:
    Root()
    {
        LookAndFeel::setDefaultLookAndFeel(&lnf);
        factory = makeFactory();
        presetDir = File::getSpecialLocation(File::userDocumentsDirectory).getChildFile("CerberusFX");
        presetDir.createDirectory();

        deviceManager.initialise(1, 2, nullptr, true);
        player.setProcessor(&fx);
        deviceManager.addAudioCallback(&player);

        for (int i = 0; i < 4; ++i) { panels[i] = std::make_unique<SlotPanel>(fx.apvts, i); addAndMakeVisible(*panels[i]); }

        title.setText("CerberusFX", dontSendNotification);
        title.setFont(Font(FontOptions(30.f, Font::bold)));
        addAndMakeVisible(title);
        sub.setText("Live guitar effects", dontSendNotification);
        sub.setFont(Font(FontOptions(14.f)));
        sub.setColour(Label::textColourId, Colour(0xff8a93a3));
        addAndMakeVisible(sub);

        presetBox.setEditableText(true);
        presetBox.setTextWhenNothingSelected("Pick a preset, or type a name and press Save");
        addAndMakeVisible(presetBox);
        saveBtn.setButtonText("Save");
        audioBtn.setButtonText("Audio Settings");
        addAndMakeVisible(saveBtn); addAndMakeVisible(audioBtn);
        inK = std::make_unique<Knob>(fx.apvts, "in_gain", Colour(0xffe5e7eb));  inK->setLabel("Input");
        outK = std::make_unique<Knob>(fx.apvts, "out_gain", Colour(0xffe5e7eb)); outK->setLabel("Output");
        addAndMakeVisible(*inK); addAndMakeVisible(*outK);
        addAndMakeVisible(inMeter); addAndMakeVisible(outMeter);
        for (auto* l : { &inLbl, &outLbl })
        {
            l->setFont(Font(FontOptions(12.f, Font::bold)));
            l->setColour(Label::textColourId, Colour(0xff8a93a3));
            addAndMakeVisible(l);
        }
        inLbl.setText("IN", dontSendNotification); outLbl.setText("OUT", dontSendNotification);

        presetBox.onChange = [this] {
            const int id = presetBox.getSelectedId();
            if (id >= 1 && id < 100) applyValues(factory[(size_t) id - 1].second);
            else if (id >= 100 && (size_t) (id - 100) < userFiles.size())
                if (auto xml = parseXML(userFiles[(size_t) (id - 100)])) fx.apvts.replaceState(ValueTree::fromXml(*xml));
        };
        saveBtn.onClick = [this] {
            String name = presetBox.getText().trim().removeCharacters("\\/:*?\"<>|");
            if (name.isEmpty()) name = "My Preset";
            for (auto& fp : factory) if (fp.first == name) name << " (mine)";
            if (auto xml = fx.apvts.copyState().createXml()) xml->writeTo(presetDir.getChildFile(name + ".cfx"));
            refreshPresets(name);
        };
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

        refreshPresets();
        applyValues(factory[0].second);
        presetBox.setSelectedId(1, dontSendNotification);
        setSize(980, 800);
        startTimerHz(30);
    }

    ~Root() override
    {
        stopTimer();
        deviceManager.removeAudioCallback(&player);
        player.setProcessor(nullptr);
        LookAndFeel::setDefaultLookAndFeel(nullptr);
    }

    void paint(Graphics& g) override { g.fillAll(Colour(0xff14161c)); }

    void resized() override
    {
        auto r = getLocalBounds().reduced(16);
        auto top = r.removeFromTop(92);
        auto left = top.removeFromLeft(210);
        title.setBounds(left.removeFromTop(40));
        sub.setBounds(left.removeFromTop(22));
        auto master = top.removeFromRight(200);
        inK->setBounds(master.removeFromLeft(100));
        outK->setBounds(master);
        top.removeFromRight(10);
        auto row1 = top.removeFromTop(34);
        audioBtn.setBounds(row1.removeFromRight(130).reduced(2));
        saveBtn.setBounds(row1.removeFromRight(80).reduced(2));
        presetBox.setBounds(row1.reduced(2));
        top.removeFromTop(8);
        auto m1 = top.removeFromTop(16); inLbl.setBounds(m1.removeFromLeft(34)); inMeter.setBounds(m1.reduced(0, 2));
        auto m2 = top.removeFromTop(16); outLbl.setBounds(m2.removeFromLeft(34)); outMeter.setBounds(m2.reduced(0, 2));

        r.removeFromTop(10);
        const int h = (r.getHeight() - 3 * 10) / 4;
        for (int i = 0; i < 4; ++i) { panels[i]->setBounds(r.removeFromTop(h)); r.removeFromTop(10); }
    }

private:
    void timerCallback() override
    {
        inMeter.level = jmax(fx.inPeak.exchange(0.f), inMeter.level * 0.85f);
        outMeter.level = jmax(fx.outPeak.exchange(0.f), outMeter.level * 0.85f);
        inMeter.repaint(); outMeter.repaint();
    }

    void applyValues(const PV& v)
    {
        for (auto* prm : fx.getParameters())
            if (auto* r = dynamic_cast<RangedAudioParameter*>(prm)) r->setValueNotifyingHost(r->getDefaultValue());
        for (auto& kv : v)
            if (auto* r = fx.apvts.getParameter(kv.first)) r->setValueNotifyingHost(r->convertTo0to1(kv.second));
    }

    void refreshPresets(const String& select = {})
    {
        presetBox.clear(dontSendNotification);
        presetBox.addSectionHeading("Factory");
        for (size_t i = 0; i < factory.size(); ++i) presetBox.addItem(factory[i].first, (int) i + 1);
        userFiles = presetDir.findChildFiles(File::findFiles, false, "*.cfx");
        userFiles.sort();
        if (! userFiles.isEmpty())
        {
            presetBox.addSeparator();
            presetBox.addSectionHeading("My Presets");
            for (int i = 0; i < userFiles.size(); ++i) presetBox.addItem(userFiles[i].getFileNameWithoutExtension(), 100 + i);
        }
        if (select.isNotEmpty()) presetBox.setText(select, dontSendNotification);
    }

    LnF lnf;
    FX fx;
    AudioDeviceManager deviceManager;
    AudioProcessorPlayer player;
    std::unique_ptr<SlotPanel> panels[4];
    std::unique_ptr<Knob> inK, outK;
    Label title, sub, inLbl, outLbl;
    ComboBox presetBox;
    TextButton saveBtn, audioBtn;
    Meter inMeter, outMeter;
    std::vector<std::pair<String, PV>> factory;
    Array<File> userFiles;
    File presetDir;
};

class CerberusFXApp : public JUCEApplication
{
public:
    const String getApplicationName() override { return "CerberusFX"; }
    const String getApplicationVersion() override { return "0.2.0"; }
    void initialise(const String&) override { win = std::make_unique<Win>(); }
    void shutdown() override { win = nullptr; }

private:
    struct Win : DocumentWindow
    {
        Win() : DocumentWindow("CerberusFX", Colour(0xff14161c), allButtons)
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
