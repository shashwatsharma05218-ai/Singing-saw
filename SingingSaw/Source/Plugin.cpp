#include <juce_audio_utils/juce_audio_utils.h>
#include <array>
#include <cmath>

namespace
{
constexpr float twoPi = 6.283185307f;
constexpr int numVoices = 8, numPlayers = 3;

// State variable filter (TPT form)
struct SVF
{
    float g = 0, k = 1, s1 = 0, s2 = 0, bp = 0, lp = 0;
    void set (float hz, float q, float sr)
    {
        g = std::tan (0.5f * twoPi * juce::jmin (hz, sr * 0.45f) / sr);
        k = 1.0f / q;
    }
    void process (float x)
    {
        bp = (g * (x - s2) + s1) / (1.0f + g * (g + k));
        lp = s2 + g * bp;
        s1 = 2.0f * bp - s1;
        s2 = 2.0f * lp - s2;
    }
    void reset() { s1 = s2 = bp = lp = 0; }
};

// One "saw player": own vibrato and slow pitch wander
struct Player
{
    float phase = 0, phase2 = 0, phase3 = 0, vib = 0, drift = 0, driftTarget = 0;
    int driftCount = 0;
};

struct Voice
{
    int note = -1;
    bool held = false, sustained = false;
    float env = 0, velocity = 0, age = 0;
    float pitch = 60, speed = 0, target = 60;   // in semitones
    juce::uint32 order = 0;
    std::array<Player, numPlayers> players;
    SVF bow;

    bool gate() const   { return held || sustained; }
    bool active() const { return gate() || env > 0.0001f; }
};

void advance (float& p, float inc) { p += inc; p -= std::floor (p); }
}

class SingingSaw : public juce::AudioProcessor
{
public:
    SingingSaw() : AudioProcessor (BusesProperties().withOutput ("Out", juce::AudioChannelSet::stereo(), true)),
                   params (*this, nullptr, "params", layout()) {}

    static juce::AudioProcessorValueTreeState::ParameterLayout layout()
    {
        juce::AudioProcessorValueTreeState::ParameterLayout l;
        auto add = [&l] (const char* id, const char* name, float lo, float hi, float def)
        {
            l.add (std::make_unique<juce::AudioParameterFloat> (juce::ParameterID { id, 1 }, name,
                   juce::NormalisableRange<float> (lo, hi), def));
        };
        l.add (std::make_unique<juce::AudioParameterBool> (juce::ParameterID { "mono", 1 }, "Mono (one saw, legato)", true));
        add ("glide",   "Glide (s)",             0.02f, 1.0f,  0.25f);
        add ("over",    "Bend Overshoot",        0.0f,  1.0f,  0.35f);
        add ("scoop",   "Attack Scoop (semi)",   0.0f,  5.0f,  1.5f);
        add ("vrate",   "Vibrato Rate (Hz)",     3.0f,  8.0f,  5.5f);
        add ("vdepth",  "Vibrato Depth (cents)", 0.0f,  100.f, 35.0f);
        add ("drift",   "Human Drift (cents)",   0.0f,  30.0f, 8.0f);
        add ("spread",  "Ensemble Spread",       0.0f,  1.0f,  0.3f);
        add ("bright",  "Overtones",             0.0f,  1.0f,  0.25f);
        add ("bow",     "Bow Noise",             0.0f,  1.0f,  0.3f);
        add ("tone",    "Tone Cutoff (Hz)",      800.f, 12000.f, 5000.f);
        add ("attack",  "Swell (s)",             0.01f, 2.0f,  0.18f);
        add ("release", "Ring Out (s)",          0.1f,  6.0f,  1.8f);
        add ("bend",    "Wheel Range (semi)",    1.0f,  12.0f, 2.0f);
        add ("reverb",  "Room",                  0.0f,  1.0f,  0.35f);
        add ("gain",    "Volume",                0.0f,  1.0f,  0.7f);
        return l;
    }

    float get (const char* id) const { return params.getRawParameterValue (id)->load(); }

    void prepareToPlay (double rate, int) override
    {
        sr = (float) rate;
        reverb.setSampleRate (rate);
        reverb.reset();
        toneL.reset(); toneR.reset();
        held.ensureStorageAllocated (128);
        allOff();
    }
    void releaseResources() override {}

    void allOff()
    {
        for (auto& v : voices) v = Voice();
        held.clearQuick();
        pedal = false;
        wheel = mod = 0;
    }

    void start (Voice& v, int note, float vel)
    {
        const bool ringing = v.env > 0.0001f;
        if (! ringing)                      // new stroke: scoop up into the note
        {
            v.pitch = (float) note - get ("scoop");
            v.speed = 0;
            v.age = 0;
            v.bow.reset();
            for (auto& p : v.players) p.vib = random.nextFloat();
        }
        v.note = note;
        v.target = (float) note;
        v.velocity = vel;
        v.held = true;
        v.sustained = false;
        v.order = ++counter;
    }

    void noteOn (int note, float vel)
    {
        if (mono)
        {
            held.removeFirstMatchingValue (note);
            held.add (note);
            start (voices[0], note, vel);
            return;
        }
        Voice* best = nullptr;
        for (auto& v : voices) if (v.note == note && v.active()) best = &v;
        if (best == nullptr)
            for (auto& v : voices) if (! v.active()) { best = &v; break; }
        if (best == nullptr)                // steal: released first, then oldest
        {
            best = &voices[0];
            for (auto& v : voices)
                if ((! v.gate() && best->gate()) || (v.gate() == best->gate() && v.order < best->order))
                    best = &v;
        }
        start (*best, note, vel);
    }

    void release (Voice& v) { v.held = false; v.sustained = pedal; }

    void noteOff (int note)
    {
        if (mono)
        {
            held.removeFirstMatchingValue (note);
            if (! held.isEmpty()) { voices[0].note = held.getLast(); voices[0].target = (float) held.getLast(); }
            else release (voices[0]);
            return;
        }
        for (auto& v : voices) if (v.note == note && v.held) release (v);
    }

    void handle (const juce::MidiMessage& m)
    {
        if (m.isNoteOn())            noteOn (m.getNoteNumber(), m.getFloatVelocity());
        else if (m.isNoteOff())      noteOff (m.getNoteNumber());
        else if (m.isPitchWheel())   wheel = (float) (m.getPitchWheelValue() - 8192) / 8192.0f;
        else if (m.isControllerOfType (1))  mod = (float) m.getControllerValue() / 127.0f;
        else if (m.isControllerOfType (64))
        {
            pedal = m.getControllerValue() >= 64;
            if (! pedal) for (auto& v : voices) v.sustained = false;
        }
        else if (m.isAllNotesOff() || m.isAllSoundOff()) allOff();
    }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) override
    {
        juce::ScopedNoDenormals noDenormals;
        buffer.clear();

        const bool wantMono = get ("mono") > 0.5f;
        if (wantMono != mono) { allOff(); mono = wantMono; }

        int pos = 0;
        for (const auto meta : midi)
        {
            render (buffer, pos, meta.samplePosition);
            pos = meta.samplePosition;
            handle (meta.getMessage());
        }
        render (buffer, pos, buffer.getNumSamples());

        juce::Reverb::Parameters r;
        r.roomSize = 0.8f;
        r.damping = 0.4f;
        r.wetLevel = get ("reverb") * 0.5f;
        r.dryLevel = 0.8f;
        r.width = 1.0f;
        reverb.setParameters (r);
        reverb.processStereo (buffer.getWritePointer (0), buffer.getWritePointer (1), buffer.getNumSamples());
    }

    void render (juce::AudioBuffer<float>& buffer, int from, int to)
    {
        if (to <= from) return;
        auto* left = buffer.getWritePointer (0);
        auto* right = buffer.getWritePointer (1);

        const float dt = 1.0f / sr;
        const float w = 5.0f / get ("glide");                 // pitch spring stiffness
        const float damping = 1.0f - 0.65f * get ("over");    // < 1 overshoots like a flexed blade
        const float scoopless = get ("vdepth") + 40.0f * mod;
        const float vrate = get ("vrate"), drift = get ("drift"), spread = get ("spread");
        const float bright = get ("bright"), bowAmt = get ("bow"), gain = get ("gain");
        const float up = 1.0f - std::exp (-dt * 4.0f / get ("attack"));
        const float down = 1.0f - std::exp (-dt * 5.0f / get ("release"));
        const float driftCoef = 1.0f - std::exp (-dt / 0.15f);
        const float wheelSemis = wheel * get ("bend");
        toneL.set (get ("tone"), 0.707f, sr);
        toneR.set (get ("tone"), 0.707f, sr);

        for (int i = from; i < to; ++i)
        {
            float l = 0, r = 0;
            for (auto& v : voices)
            {
                if (! v.active()) continue;

                // bending: damped spring pulls the pitch toward the target note
                v.speed += (w * w * (v.target - v.pitch) - 2.0f * damping * w * v.speed) * dt;
                v.pitch += v.speed * dt;
                v.age += dt;
                const float goal = v.gate() ? 0.4f + 0.6f * v.velocity : 0.0f;
                v.env += (goal - v.env) * (v.gate() ? up : down);

                const float vibFade = juce::jlimit (0.0f, 1.0f, (v.age - 0.15f) / 0.6f);
                const float hz = 440.0f * std::exp2 ((v.pitch + wheelSemis - 69.0f) / 12.0f);

                float sumL = 0, sumR = 0;
                for (int n = 0; n < numPlayers; ++n)
                {
                    auto& p = v.players[(size_t) n];
                    if (--p.driftCount <= 0)
                    {
                        p.driftTarget = random.nextFloat() * 2.0f - 1.0f;
                        p.driftCount = (int) (sr * (0.1f + 0.3f * random.nextFloat()));
                    }
                    p.drift += (p.driftTarget - p.drift) * driftCoef;
                    advance (p.vib, vrate * (1.0f + 0.07f * (float) (n - 1) + 0.1f * p.drift) * dt);

                    const float wobble = std::sin (twoPi * p.vib);
                    const float cents = scoopless * vibFade * wobble + drift * p.drift
                                        + spread * 14.0f * (float) (n - 1);
                    const float f = hz * std::exp2 (cents / 1200.0f);

                    // nearly a sine, with faint, slightly stretched partials
                    advance (p.phase,  f * dt);
                    advance (p.phase2, f * 2.003f * dt);
                    advance (p.phase3, f * 3.011f * dt);
                    float s = std::sin (twoPi * p.phase);
                    if (f * 2.0f < sr * 0.45f) s += 0.3f  * bright * std::sin (twoPi * p.phase2);
                    if (f * 3.1f < sr * 0.45f) s += 0.15f * bright * std::sin (twoPi * p.phase3);
                    s *= 1.0f + 0.12f * vibFade * wobble;

                    // Spread 0 = centre player only
                    const float level = n == 1 ? 1.0f : juce::jmin (1.0f, spread * 2.0f) * 0.7f;
                    const float pan = 0.5f + 0.4f * spread * (float) (n - 1);
                    sumL += s * level * (1.0f - pan);
                    sumR += s * level * pan;
                }

                // bow: noise ringing a narrow resonant filter at the note, plus a little hiss
                const float q = 150.0f;
                v.bow.set (hz, q, sr);
                const float noise = random.nextFloat() * 2.0f - 1.0f;
                v.bow.process (noise);
                const float norm = 1.0f / std::sqrt (0.333f * q * 3.1416f * juce::jmin (hz, sr * 0.45f) / sr);
                const float bowing = bowAmt * (v.gate() ? 1.0f : 0.3f);
                const float scrape = bowing * (0.12f * v.bow.bp * norm + 0.012f * noise);

                l += (sumL + scrape) * v.env;
                r += (sumR + scrape) * v.env;
            }
            toneL.process (l * 0.35f);
            toneR.process (r * 0.35f);
            left[i] = std::tanh (toneL.lp) * gain;
            right[i] = std::tanh (toneR.lp) * gain;
        }
    }

    bool isBusesLayoutSupported (const BusesLayout& b) const override { return b.getMainOutputChannelSet() == juce::AudioChannelSet::stereo(); }
    juce::AudioProcessorEditor* createEditor() override { return new juce::GenericAudioProcessorEditor (*this); }
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "Singing Saw"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 8.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}
    void getStateInformation (juce::MemoryBlock& data) override
    {
        if (auto xml = params.copyState().createXml()) copyXmlToBinary (*xml, data);
    }
    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size)) params.replaceState (juce::ValueTree::fromXml (*xml));
    }

private:
    juce::AudioProcessorValueTreeState params;
    std::array<Voice, numVoices> voices;
    juce::Array<int> held;
    juce::Random random;
    juce::Reverb reverb;
    SVF toneL, toneR;
    float sr = 44100, wheel = 0, mod = 0;
    bool mono = true, pedal = false;
    juce::uint32 counter = 0;
};

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new SingingSaw(); }
