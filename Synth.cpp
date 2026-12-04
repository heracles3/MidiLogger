#include "public.sdk/source/vst/vstaudioeffect.h"
#include "public.sdk/source/vst/vsteditcontroller.h"
#include "public.sdk/source/main/pluginfactory.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <string>

using namespace Steinberg;
using namespace Steinberg::Vst;

static const FUID ProcUID (0x53554253, 0x594E5448, 0x50524F43, 0x00000001);
static const FUID CtrlUID (0x53554253, 0x594E5448, 0x43545252, 0x00000002);

struct Params
{
    int wave = 0;            // 0 saw, 1 sine, 2 square, 3 triangle
    float a = 0.01f, d = 0.2f, s = 0.7f, r = 0.3f;
    float cutoff = 4000.f, kf = 0.5f, gain = -12.f;
};

static std::string trim (std::string s)
{
    const char* ws = " \t\r\n";
    size_t b = s.find_first_not_of (ws);
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of (ws);
    return s.substr (b, e - b + 1);
}

static void loadParams (const std::string& p1, const std::string& p2, Params& p)
{
    FILE* f = std::fopen (p1.c_str (), "r");
    if (!f) f = std::fopen (p2.c_str (), "r");
    if (!f)
    {
        f = std::fopen (p1.c_str (), "w");
        if (!f) f = std::fopen (p2.c_str (), "w");
        if (f)
        {
            std::fputs ("wave=saw\nattack=0.01\ndecay=0.2\nsustain=0.7\nrelease=0.3\n"
                        "cutoff=4000\nkeyfollow=0.5\ngain=-12\n"
                        "# wave: saw, sine, square, triangle\n"
                        "# attack/decay/release in Sekunden, sustain 0..1\n"
                        "# cutoff in Hz, keyfollow 0..1, gain in dB\n", f);
            std::fclose (f);
        }
        return;
    }
    char line[256];
    while (std::fgets (line, sizeof line, f))
    {
        std::string s (line);
        size_t eq = s.find ('=');
        if (eq == std::string::npos) continue;
        std::string k = trim (s.substr (0, eq)), v = trim (s.substr (eq + 1));
        std::transform (k.begin (), k.end (), k.begin (), ::tolower);
        std::transform (v.begin (), v.end (), v.begin (), ::tolower);
        float x = (float)std::atof (v.c_str ());
        if (k == "wave")
        {
            if (v == "saw") p.wave = 0;
            else if (v == "sine") p.wave = 1;
            else if (v == "square") p.wave = 2;
            else if (v == "triangle") p.wave = 3;
        }
        else if (k == "attack") p.a = std::max (0.0005f, x);
        else if (k == "decay") p.d = std::max (0.0005f, x);
        else if (k == "sustain") p.s = std::min (1.f, std::max (0.f, x));
        else if (k == "release") p.r = std::max (0.0005f, x);
        else if (k == "cutoff") p.cutoff = std::min (20000.f, std::max (20.f, x));
        else if (k == "keyfollow") p.kf = std::min (1.f, std::max (0.f, x));
        else if (k == "gain") p.gain = x;
    }
    std::fclose (f);
}

static double polyBlep (double t, double dt)
{
    if (t < dt) { t /= dt; return t + t - t * t - 1.0; }
    if (t > 1.0 - dt) { t = (t - 1.0) / dt; return t * t + t + t + 1.0; }
    return 0.0;
}

struct Voice
{
    enum Stage { Idle, A, D, S, R };
    Stage st = Idle;
    bool released = false;
    int pitch = 0, noteId = -1;
    int16 ch = 0;
    float tuning = 0.f, vel = 0.f, level = 0.f, relStep = 0.f;
    double phase = 0, dt = 0, ic1 = 0, ic2 = 0, a1 = 0, a2 = 0, a3 = 0;
    unsigned long long age = 0;
    Params p;
};

class SynthProcessor : public AudioEffect
{
public:
    SynthProcessor () { setControllerClass (CtrlUID); }
    static FUnknown* createInstance (void*) { return (IAudioProcessor*)new SynthProcessor; }

    tresult PLUGIN_API initialize (FUnknown* context) SMTG_OVERRIDE
    {
        tresult r = AudioEffect::initialize (context);
        if (r != kResultOk) return r;
        addEventInput (STR16 ("Event In"), 16);
        addAudioOutput (STR16 ("Stereo Out"), SpeakerArr::kStereo);
        const char* home = std::getenv ("USERPROFILE");
        std::string base = home ? home : "C:";
        path1 = base + "\\Desktop\\SubSynth.ini";
        path2 = base + "\\SubSynth.ini";
        loadParams (path1, path2, cur);
        return kResultOk;
    }

    tresult PLUGIN_API setupProcessing (ProcessSetup& s) SMTG_OVERRIDE
    {
        sr = s.sampleRate;
        return AudioEffect::setupProcessing (s);
    }

    tresult PLUGIN_API process (ProcessData& data) SMTG_OVERRIDE
    {
        int32 n = data.numSamples;
        if (data.numOutputs < 1 || !data.outputs[0].channelBuffers32 || n <= 0) return kResultOk;
        AudioBusBuffers& out = data.outputs[0];
        for (int32 c = 0; c < out.numChannels; c++)
            std::memset (out.channelBuffers32[c], 0, n * sizeof (float));

        int32 ne = data.inputEvents ? data.inputEvents->getEventCount () : 0;
        int32 ei = 0;
        Event e;
        bool have = ne > 0 && data.inputEvents->getEvent (0, e) == kResultOk;
        int32 pos = 0;
        while (pos < n)
        {
            while (have && e.sampleOffset <= pos)
            {
                handle (e);
                ei++;
                have = ei < ne && data.inputEvents->getEvent (ei, e) == kResultOk;
            }
            int32 end = n;
            if (have) end = std::min (n, std::max (pos + 1, (int32)e.sampleOffset));
            render (out, pos, end);
            pos = end;
        }
        out.silenceFlags = 0;
        return kResultOk;
    }

private:
    static constexpr int NV = 16;
    Voice v[NV];
    Params cur;
    double sr = 44100.0;
    unsigned long long counter = 0;
    std::string path1, path2;

    void handle (const Event& e)
    {
        if (e.type == Event::kNoteOnEvent)
        {
            loadParams (path1, path2, cur);
            Voice* t = nullptr;
            for (auto& x : v) if (x.st == Voice::Idle) { t = &x; break; }
            if (!t) { t = &v[0]; for (auto& x : v) if (x.age < t->age) t = &x; }
            t->p = cur;
            t->pitch = e.noteOn.pitch; t->ch = e.noteOn.channel;
            t->noteId = e.noteOn.noteId; t->tuning = e.noteOn.tuning;
            t->vel = e.noteOn.velocity;
            t->released = false; t->level = 0.f; t->st = Voice::A;
            t->phase = 0; t->ic1 = t->ic2 = 0; t->age = ++counter;

            double semis = t->pitch + t->tuning / 100.0;       // mikrotonale Tonhöhe
            double freq = 440.0 * std::pow (2.0, (semis - 69.0) / 12.0);
            t->dt = freq / sr;
            double fc = t->p.cutoff * std::pow (2.0, (semis - 60.0) / 12.0 * t->p.kf);   // Keyfollow
            fc = std::min (std::max (fc, 20.0), 0.45 * sr);
            double g = std::tan (3.14159265358979 * fc / sr), k = 1.0 / 0.707;
            t->a1 = 1.0 / (1.0 + g * (g + k)); t->a2 = g * t->a1; t->a3 = g * t->a2;
        }
        else if (e.type == Event::kNoteOffEvent)
        {
            Voice* best = nullptr;
            for (auto& x : v)
            {
                if (x.st == Voice::Idle || x.released) continue;
                bool idMatch = e.noteOff.noteId >= 0 && x.noteId == e.noteOff.noteId;
                bool pMatch = x.pitch == e.noteOff.pitch && x.ch == e.noteOff.channel
                              && std::fabs (x.tuning - e.noteOff.tuning) < 0.01f;
                if ((idMatch || pMatch) && (!best || x.age < best->age)) best = &x;
            }
            if (!best)
                for (auto& x : v)
                    if (x.st != Voice::Idle && !x.released && x.pitch == e.noteOff.pitch && (!best || x.age < best->age)) best = &x;
            if (best)
            {
                best->released = true;
                best->relStep = best->level / (float)(best->p.r * sr);
                best->st = Voice::R;
            }
        }
    }

    void render (AudioBusBuffers& out, int32 from, int32 to)
    {
        float* L = out.channelBuffers32[0];
        float* R = out.numChannels > 1 ? out.channelBuffers32[1] : nullptr;
        for (auto& x : v)
        {
            if (x.st == Voice::Idle) continue;
            float gain = std::pow (10.f, x.p.gain / 20.f);
            for (int32 i = from; i < to && x.st != Voice::Idle; i++)
            {
                double t = x.phase, s;
                switch (x.p.wave)
                {
                    case 0: s = 2.0 * t - 1.0 - polyBlep (t, x.dt); break;
                    case 1: s = std::sin (6.283185307179586 * t); break;
                    case 2: s = (t < 0.5 ? 1.0 : -1.0) + polyBlep (t, x.dt) - polyBlep (std::fmod (t + 0.5, 1.0), x.dt); break;
                    default: s = 2.0 * std::fabs (2.0 * t - 1.0) - 1.0; break;
                }
                x.phase += x.dt; if (x.phase >= 1.0) x.phase -= 1.0;

                double v3 = s - x.ic2;
                double v1 = x.a1 * x.ic1 + x.a2 * v3;
                double v2 = x.ic2 + x.a2 * x.ic1 + x.a3 * v3;
                x.ic1 = 2.0 * v1 - x.ic1;
                x.ic2 = 2.0 * v2 - x.ic2;

                switch (x.st)
                {
                    case Voice::A: x.level += 1.f / (float)(x.p.a * sr); if (x.level >= 1.f) { x.level = 1.f; x.st = Voice::D; } break;
                    case Voice::D: x.level -= (1.f - x.p.s) / (float)(x.p.d * sr); if (x.level <= x.p.s) { x.level = x.p.s; x.st = Voice::S; } break;
                    case Voice::S: x.level = x.p.s; break;
                    case Voice::R: x.level -= x.relStep; if (x.level <= 0.f) { x.level = 0.f; x.st = Voice::Idle; } break;
                    default: break;
                }
                float o = (float)v2 * x.level * x.vel * gain;
                L[i] += o; if (R) R[i] += o;
            }
        }
    }
};

class SynthController : public EditController
{
public:
    static FUnknown* createInstance (void*) { return (IEditController*)new SynthController; }
};

bool InitModule () { return true; }
bool DeinitModule () { return true; }

BEGIN_FACTORY_DEF ("SubSynth", "https://example.com", "mailto:none@example.com")
    DEF_CLASS2 (INLINE_UID_FROM_FUID (ProcUID), PClassInfo::kManyInstances, kVstAudioEffectClass,
                "SubSynth", Vst::kDistributable, "Instrument|Synth", "0.1.0", "VST 3.7", SynthProcessor::createInstance)
    DEF_CLASS2 (INLINE_UID_FROM_FUID (CtrlUID), PClassInfo::kManyInstances, kVstComponentControllerClass,
                "SubSynth Controller", 0, "", "0.1.0", "VST 3.7", SynthController::createInstance)
END_FACTORY
