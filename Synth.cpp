#define NOMINMAX
#include "public.sdk/source/vst/vstaudioeffect.h"
#include "public.sdk/source/vst/vsteditcontroller.h"
#include "public.sdk/source/main/pluginfactory.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include "pluginterfaces/gui/iplugview.h"
#include "base/source/fstreamer.h"
#include "base/source/fobject.h"
#include <windows.h>
#include <commctrl.h>
#pragma comment(lib, "comctl32.lib")
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cmath>
#include <algorithm>

using namespace Steinberg;
using namespace Steinberg::Vst;

static const FUID ProcUID (0x53554253, 0x594E5448, 0x50524F43, 0x00000001);
static const FUID CtrlUID (0x53554253, 0x594E5448, 0x43545252, 0x00000002);

enum { kWave, kAttack, kDecay, kSustain, kRelease, kCutoff, kKeyfollow, kGain, kHarmonics, kNumParams };
static const int kNumWaves = 5;      // saw, sine, square, triangle, additive
static const int kMaxHarm = 24;

static double timeFromNorm (double x)   { return 0.001 * std::pow (5000.0, x); }
static double normFromTime (double t)   { return std::log (t / 0.001) / std::log (5000.0); }
static double cutoffFromNorm (double x) { return 20.0 * std::pow (1000.0, x); }
static double normFromCutoff (double f) { return std::log (f / 20.0) / std::log (1000.0); }
static double gainFromNorm (double x)   { return -36.0 + 42.0 * x; }
static double normFromGain (double g)   { return (g + 36.0) / 42.0; }
static int harmFromNorm (double x)      { return 1 + (int)(x * (kMaxHarm - 1) + 0.5); }

static double defaultNorm (int i)
{
    switch (i)
    {
        case kWave: return 0.0;
        case kAttack: return normFromTime (0.01);
        case kDecay: return normFromTime (0.2);
        case kSustain: return 0.7;
        case kRelease: return normFromTime (0.3);
        case kCutoff: return normFromCutoff (4000.0);
        case kKeyfollow: return 0.5;
        case kGain: return normFromGain (-12.0);
        default: return 7.0 / (kMaxHarm - 1);   // 8 Harmonische
    }
}

struct Params
{
    int wave = 0, harm = 8;
    float a = 0.01f, d = 0.2f, s = 0.7f, r = 0.3f;
    float cutoff = 4000.f, kf = 0.5f, gain = -12.f;
};

static Params fromNorm (const double* pn)
{
    Params p;
    p.wave = std::min (kNumWaves - 1, std::max (0, (int)(pn[kWave] * (kNumWaves - 1) + 0.5)));
    p.harm = harmFromNorm (pn[kHarmonics]);
    p.a = (float)timeFromNorm (pn[kAttack]);
    p.d = (float)timeFromNorm (pn[kDecay]);
    p.s = (float)pn[kSustain];
    p.r = (float)timeFromNorm (pn[kRelease]);
    p.cutoff = (float)cutoffFromNorm (pn[kCutoff]);
    p.kf = (float)pn[kKeyfollow];
    p.gain = (float)gainFromNorm (pn[kGain]);
    return p;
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
    int pitch = 0, noteId = -1, nh = 1;
    int16 ch = 0;
    float tuning = 0.f, vel = 0.f, level = 0.f, relStep = 0.f;
    double phase = 0, dt = 0, ic1 = 0, ic2 = 0, a1 = 0, a2 = 0, a3 = 0, addScale = 1.0;
    unsigned long long age = 0;
    Params p;
};

class SynthProcessor : public AudioEffect
{
public:
    SynthProcessor ()
    {
        setControllerClass (CtrlUID);
        for (int i = 0; i < kNumParams; i++) pn[i] = defaultNorm (i);
    }
    static FUnknown* createInstance (void*) { return (IAudioProcessor*)new SynthProcessor; }

    tresult PLUGIN_API initialize (FUnknown* context) SMTG_OVERRIDE
    {
        tresult r = AudioEffect::initialize (context);
        if (r != kResultOk) return r;
        addEventInput (STR16 ("Event In"), 16);
        addAudioOutput (STR16 ("Stereo Out"), SpeakerArr::kStereo);
        return kResultOk;
    }

    tresult PLUGIN_API setupProcessing (ProcessSetup& s) SMTG_OVERRIDE
    {
        sr = s.sampleRate;
        return AudioEffect::setupProcessing (s);
    }

    tresult PLUGIN_API setState (IBStream* state) SMTG_OVERRIDE
    {
        IBStreamer s (state, kLittleEndian);
        for (int i = 0; i < kNumParams; i++)
        {
            double d;
            if (!s.readDouble (d)) break;     // ältere Stände haben weniger Werte
            pn[i] = std::min (1.0, std::max (0.0, d));
        }
        return kResultOk;
    }

    tresult PLUGIN_API getState (IBStream* state) SMTG_OVERRIDE
    {
        IBStreamer s (state, kLittleEndian);
        for (int i = 0; i < kNumParams; i++) s.writeDouble (pn[i]);
        return kResultOk;
    }

    tresult PLUGIN_API notify (IMessage* msg) SMTG_OVERRIDE
    {
        if (!msg) return kInvalidArgument;
        if (std::strcmp (msg->getMessageID (), "SubSynthParam") == 0)
        {
            int64 id = -1; double val = 0;
            if (msg->getAttributes ()->getInt ("id", id) == kResultOk &&
                msg->getAttributes ()->getFloat ("value", val) == kResultOk &&
                id >= 0 && id < kNumParams)
                pn[id] = std::min (1.0, std::max (0.0, val));
            return kResultOk;
        }
        return AudioEffect::notify (msg);
    }

    tresult PLUGIN_API process (ProcessData& data) SMTG_OVERRIDE
    {
        if (data.inputParameterChanges)
        {
            int32 nq = data.inputParameterChanges->getParameterCount ();
            for (int32 q = 0; q < nq; q++)
            {
                IParamValueQueue* qu = data.inputParameterChanges->getParameterData (q);
                if (!qu) continue;
                ParamID id = qu->getParameterId ();
                int32 pc = qu->getPointCount ();
                if (pc <= 0 || id >= (ParamID)kNumParams) continue;
                int32 off; ParamValue val;
                if (qu->getPoint (pc - 1, off, val) == kResultTrue) pn[id] = val;
            }
        }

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
    double pn[kNumParams];
    double sr = 44100.0;
    unsigned long long counter = 0;

    void handle (const Event& e)
    {
        if (e.type == Event::kNoteOnEvent)
        {
            Voice* t = nullptr;
            for (auto& x : v) if (x.st == Voice::Idle) { t = &x; break; }
            if (!t) { t = &v[0]; for (auto& x : v) if (x.age < t->age) t = &x; }
            t->p = fromNorm (pn);
            t->pitch = e.noteOn.pitch; t->ch = e.noteOn.channel;
            t->noteId = e.noteOn.noteId; t->tuning = e.noteOn.tuning;
            t->vel = e.noteOn.velocity;
            t->released = false; t->level = 0.f; t->st = Voice::A;
            t->phase = 0; t->ic1 = t->ic2 = 0; t->age = ++counter;

            double semis = t->pitch + t->tuning / 100.0;
            double freq = 440.0 * std::pow (2.0, (semis - 69.0) / 12.0);
            t->dt = freq / sr;

            int maxH = std::max (1, (int)std::floor (0.45 * sr / freq));
            t->nh = std::min (t->p.harm, maxH);
            double sum = 0.0;
            for (int h = 1; h <= t->nh; h++) sum += 1.0 / ((double)h * h);
            t->addScale = 1.0 / std::sqrt (sum);

            double fc = t->p.cutoff * std::pow (2.0, (semis - 60.0) / 12.0 * t->p.kf);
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
                    case 3: s = 2.0 * std::fabs (2.0 * t - 1.0) - 1.0; break;
                    default:
                    {
                        double acc = 0.0;
                        for (int h = 1; h <= x.nh; h++)
                            acc += std::sin (6.283185307179586 * h * t) / h;
                        s = acc * x.addScale;
                        break;
                    }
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

// ---------------- GUI (Win32, rosa) ----------------

#define PINK_BG   RGB (255, 205, 225)
#define PINK_TEXT RGB (120, 10, 70)

static HBRUSH pinkBrush ()
{
    static HBRUSH b = CreateSolidBrush (PINK_BG);
    return b;
}

static void paramText (int id, double x, wchar_t* b, size_t n)
{
    switch (id)
    {
        case kAttack: case kDecay: case kRelease: swprintf (b, n, L"%.3f s", timeFromNorm (x)); break;
        case kSustain: swprintf (b, n, L"%.2f", x); break;
        case kCutoff: swprintf (b, n, L"%.0f Hz", cutoffFromNorm (x)); break;
        case kKeyfollow: swprintf (b, n, L"%.2f", x); break;
        case kGain: swprintf (b, n, L"%.1f dB", gainFromNorm (x)); break;
        case kHarmonics: swprintf (b, n, L"%d", harmFromNorm (x)); break;
        default: b[0] = 0;
    }
}

struct ParamSender { virtual void sendParam (int id, double x) = 0; };

class SynthView : public FObject, public IPlugView
{
public:
    SynthView (EditController* c, ParamSender* s) : ctrl (c), sender (s) {}

    tresult PLUGIN_API isPlatformTypeSupported (FIDString type) SMTG_OVERRIDE
    { return std::strcmp (type, kPlatformTypeHWND) == 0 ? kResultTrue : kResultFalse; }

    tresult PLUGIN_API attached (void* parent, FIDString type) SMTG_OVERRIDE
    {
        if (std::strcmp (type, kPlatformTypeHWND) != 0) return kResultFalse;
        registerClass ();
        hwnd = CreateWindowExW (0, kClass, L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
                                0, 0, kW, kH, (HWND)parent, nullptr, GetModuleHandleW (nullptr), this);
        return hwnd ? kResultTrue : kResultFalse;
    }
    tresult PLUGIN_API removed () SMTG_OVERRIDE
    {
        if (hwnd) { DestroyWindow (hwnd); hwnd = nullptr; }
        if (titleFont) { DeleteObject (titleFont); titleFont = nullptr; }
        return kResultTrue;
    }
    tresult PLUGIN_API onWheel (float) SMTG_OVERRIDE { return kResultFalse; }
    tresult PLUGIN_API onKeyDown (char16, int16, int16) SMTG_OVERRIDE { return kResultFalse; }
    tresult PLUGIN_API onKeyUp (char16, int16, int16) SMTG_OVERRIDE { return kResultFalse; }
    tresult PLUGIN_API getSize (ViewRect* size) SMTG_OVERRIDE
    { if (!size) return kInvalidArgument; *size = ViewRect (0, 0, kW, kH); return kResultTrue; }
    tresult PLUGIN_API onSize (ViewRect*) SMTG_OVERRIDE { return kResultTrue; }
    tresult PLUGIN_API onFocus (TBool) SMTG_OVERRIDE { return kResultTrue; }
    tresult PLUGIN_API setFrame (IPlugFrame*) SMTG_OVERRIDE { return kResultTrue; }
    tresult PLUGIN_API canResize () SMTG_OVERRIDE { return kResultFalse; }
    tresult PLUGIN_API checkSizeConstraint (ViewRect*) SMTG_OVERRIDE { return kResultTrue; }

    OBJ_METHODS (SynthView, FObject)
    DEFINE_INTERFACES
        DEF_INTERFACE (IPlugView)
    END_DEFINE_INTERFACES (FObject)
    REFCOUNT_METHODS (FObject)

private:
    static constexpr int kW = 540, kH = 395;
    static constexpr const wchar_t* kClass = L"SubSynthViewClass";
    EditController* ctrl;
    ParamSender* sender;
    HWND hwnd = nullptr;
    HWND ctl[kNumParams] {};
    HWND txt[kNumParams] {};
    HFONT titleFont = nullptr;

    static int rangeMax (int i) { return i == kHarmonics ? (kMaxHarm - 1) : 1000; }

    static void registerClass ()
    {
        static bool done = false;
        if (done) return;
        INITCOMMONCONTROLSEX ic { sizeof (ic), ICC_BAR_CLASSES };
        InitCommonControlsEx (&ic);
        WNDCLASSW wc {};
        wc.lpfnWndProc = wndProc;
        wc.hInstance = GetModuleHandleW (nullptr);
        wc.lpszClassName = kClass;
        wc.hbrBackground = pinkBrush ();
        wc.hCursor = LoadCursor (nullptr, IDC_ARROW);
        RegisterClassW (&wc);
        done = true;
    }

    static LRESULT CALLBACK wndProc (HWND h, UINT m, WPARAM w, LPARAM l)
    {
        SynthView* self = (SynthView*)GetWindowLongPtrW (h, GWLP_USERDATA);
        if (m == WM_NCCREATE)
            SetWindowLongPtrW (h, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)l)->lpCreateParams);
        else if (m == WM_CREATE && self) self->createControls (h);
        else if (m == WM_HSCROLL && self) self->onSlider ((HWND)l);
        else if (m == WM_COMMAND && self && HIWORD (w) == CBN_SELCHANGE) self->onCombo ((HWND)l);
        else if (m == WM_CTLCOLORSTATIC)
        {
            HDC dc = (HDC)w;
            SetTextColor (dc, PINK_TEXT);
            SetBkColor (dc, PINK_BG);
            return (LRESULT)pinkBrush ();
        }
        return DefWindowProcW (h, m, w, l);
    }

    void createControls (HWND h)
    {
        static const wchar_t* names[kNumParams] = { L"Waveform", L"Attack", L"Decay", L"Sustain",
                                                    L"Release", L"Cutoff", L"Keyfollow", L"Gain", L"Harmonics" };
        HFONT font = (HFONT)GetStockObject (DEFAULT_GUI_FONT);
        HINSTANCE inst = GetModuleHandleW (nullptr);

        titleFont = CreateFontW (30, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                 DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        HWND title = CreateWindowExW (0, L"STATIC", L"SubSynth", WS_CHILD | WS_VISIBLE, 15, 12, 300, 38, h, nullptr, inst, nullptr);
        SendMessageW (title, WM_SETFONT, (WPARAM)titleFont, TRUE);

        for (int i = 0; i < kNumParams; i++)
        {
            int y = 62 + i * 33;
            HWND lab = CreateWindowExW (0, L"STATIC", names[i], WS_CHILD | WS_VISIBLE, 15, y + 4, 100, 20, h, nullptr, inst, nullptr);
            SendMessageW (lab, WM_SETFONT, (WPARAM)font, TRUE);
            double x = ctrl->getParamNormalized (i);
            if (i == kWave)
            {
                ctl[i] = CreateWindowExW (0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                                          125, y, 160, 150, h, nullptr, inst, nullptr);
                SendMessageW (ctl[i], WM_SETFONT, (WPARAM)font, TRUE);
                const wchar_t* w[kNumWaves] = { L"Sawtooth", L"Sine", L"Square", L"Triangle", L"Additive" };
                for (auto s : w) SendMessageW (ctl[i], CB_ADDSTRING, 0, (LPARAM)s);
                int idx = (int)(x * (kNumWaves - 1) + 0.5);
                SendMessageW (ctl[i], CB_SETCURSEL, (WPARAM)idx, 0);
            }
            else
            {
                ctl[i] = CreateWindowExW (0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_NOTICKS,
                                          125, y, 290, 26, h, nullptr, inst, nullptr);
                SendMessageW (ctl[i], TBM_SETRANGE, TRUE, MAKELONG (0, rangeMax (i)));
                SendMessageW (ctl[i], TBM_SETPOS, TRUE, (LPARAM)(x * rangeMax (i) + 0.5));
                txt[i] = CreateWindowExW (0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 425, y + 4, 100, 20, h, nullptr, inst, nullptr);
                SendMessageW (txt[i], WM_SETFONT, (WPARAM)font, TRUE);
                updateText (i, x);
            }
        }
        updateEnable ((int)(ctrl->getParamNormalized (kWave) * (kNumWaves - 1) + 0.5));
    }

    void updateEnable (int wave)
    {
        if (ctl[kHarmonics]) EnableWindow (ctl[kHarmonics], wave == kNumWaves - 1);
    }

    void updateText (int i, double x)
    {
        if (!txt[i]) return;
        wchar_t b[64];
        paramText (i, x, b, 64);
        SetWindowTextW (txt[i], b);
    }

    void apply (int i, double x)
    {
        ctrl->beginEdit (i);
        ctrl->setParamNormalized (i, x);
        ctrl->performEdit (i, x);
        if (sender) sender->sendParam (i, x);
        ctrl->endEdit (i);
    }

    void onSlider (HWND c)
    {
        for (int i = 1; i < kNumParams; i++)
            if (ctl[i] == c)
            {
                double x = (double)SendMessageW (c, TBM_GETPOS, 0, 0) / rangeMax (i);
                apply (i, x);
                updateText (i, x);
            }
    }

    void onCombo (HWND c)
    {
        if (ctl[kWave] != c) return;
        int idx = (int)SendMessageW (c, CB_GETCURSEL, 0, 0);
        if (idx >= 0)
        {
            apply (kWave, idx / (double)(kNumWaves - 1));
            updateEnable (idx);
        }
    }
};

class SynthController : public EditController, public ParamSender
{
public:
    static FUnknown* createInstance (void*) { return (IEditController*)new SynthController; }

    tresult PLUGIN_API initialize (FUnknown* context) SMTG_OVERRIDE
    {
        tresult r = EditController::initialize (context);
        if (r != kResultOk) return r;
        auto* w = new StringListParameter (STR16 ("Waveform"), kWave);
        w->appendString (STR16 ("Sawtooth")); w->appendString (STR16 ("Sine"));
        w->appendString (STR16 ("Square"));   w->appendString (STR16 ("Triangle"));
        w->appendString (STR16 ("Additive"));
        parameters.addParameter (w);
        const TChar* nm[] = { u"", u"Attack", u"Decay", u"Sustain", u"Release", u"Cutoff", u"Keyfollow", u"Gain", u"Harmonics" };
        for (int i = 1; i < kNumParams; i++)
        {
            int steps = (i == kHarmonics) ? (kMaxHarm - 1) : 0;
            parameters.addParameter (new Parameter (nm[i], i, nullptr, defaultNorm (i), steps, ParameterInfo::kCanAutomate));
        }
        return kResultOk;
    }

    tresult PLUGIN_API setComponentState (IBStream* state) SMTG_OVERRIDE
    {
        IBStreamer s (state, kLittleEndian);
        for (int i = 0; i < kNumParams; i++)
        {
            double d;
            if (!s.readDouble (d)) break;
            setParamNormalized (i, d);
        }
        return kResultOk;
    }

    void sendParam (int id, double x) SMTG_OVERRIDE
    {
        if (IMessage* m = allocateMessage ())
        {
            m->setMessageID ("SubSynthParam");
            m->getAttributes ()->setInt ("id", id);
            m->getAttributes ()->setFloat ("value", x);
            sendMessage (m);
            m->release ();
        }
    }

    IPlugView* PLUGIN_API createView (FIDString name) SMTG_OVERRIDE
    {
        if (name && std::strcmp (name, ViewType::kEditor) == 0) return new SynthView (this, this);
        return nullptr;
    }
};

bool InitModule () { return true; }
bool DeinitModule () { return true; }

BEGIN_FACTORY_DEF ("SubSynth", "https://example.com", "mailto:none@example.com")
    DEF_CLASS2 (INLINE_UID_FROM_FUID (ProcUID), PClassInfo::kManyInstances, kVstAudioEffectClass,
                "SubSynth", Vst::kDistributable, "Instrument|Synth", "0.3.0", "VST 3.7", SynthProcessor::createInstance)
    DEF_CLASS2 (INLINE_UID_FROM_FUID (CtrlUID), PClassInfo::kManyInstances, kVstComponentControllerClass,
                "SubSynth Controller", 0, "", "0.3.0", "VST 3.7", SynthController::createInstance)
END_FACTORY
