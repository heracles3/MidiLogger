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

enum { kWave, kAttack, kDecay, kSustain, kRelease, kCutoff, kKeyfollow, kGain, kHarmonics, kTilt, kOddEven, kNumParams };
static const int kNumWaves = 5;      // saw, sine, square, triangle, additive
static const int kMaxHarm = 24;
static const int kNumKnobs = 10;
static const double kMaxKeyfollow = 1.5;

static double timeFromNorm (double x)   { return 0.001 * std::pow (5000.0, x); }
static double normFromTime (double t)   { return std::log (t / 0.001) / std::log (5000.0); }
static double cutoffFromNorm (double x) { return 20.0 * std::pow (1000.0, x); }
static double normFromCutoff (double f) { return std::log (f / 20.0) / std::log (1000.0); }
static double gainFromNorm (double x)   { return -36.0 + 42.0 * x; }
static double normFromGain (double g)   { return (g + 36.0) / 42.0; }
static int harmFromNorm (double x)      { return 1 + (int)(x * (kMaxHarm - 1) + 0.5); }
static double tiltFromNorm (double x)   { return 3.0 - 4.0 * x; }   // 0.5 -> Exponent 1 (1/n)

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
        case kKeyfollow: return 0.5 / kMaxKeyfollow;
        case kGain: return normFromGain (-12.0);
        case kHarmonics: return 7.0 / (kMaxHarm - 1);
        default: return 0.5;     // Tilt, Odd/Even: Mitte
    }
}

struct Params
{
    int wave = 0, harm = 8;
    float a = 0.01f, d = 0.2f, s = 0.7f, r = 0.3f;
    float cutoff = 4000.f, kf = 0.5f, gain = -12.f;
    double tilt = 1.0;
    double oddEven = 0.0;     // -1 = nur ungerade, +1 = nur gerade Obertöne (Grundton bleibt)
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
    p.kf = (float)(pn[kKeyfollow] * kMaxKeyfollow);
    p.gain = (float)gainFromNorm (pn[kGain]);
    p.tilt = tiltFromNorm (pn[kTilt]);
    p.oddEven = (pn[kOddEven] - 0.5) * 2.0;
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
    float tuning = 0.f, vel = 0.f, level = 0.f, relStart = 0.f;
    double semis = 60.0;
    double phase = 0, dt = 0, ic1 = 0, ic2 = 0, a1 = 0, a2 = 0, a3 = 0;
    double amp[kMaxHarm] {};
    unsigned long long age = 0;
};

class SynthProcessor : public AudioEffect
{
public:
    SynthProcessor ()
    {
        setControllerClass (CtrlUID);
        for (int i = 0; i < kNumParams; i++) pn[i] = ps[i] = defaultNorm (i);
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
            if (!s.readDouble (d)) break;
            pn[i] = std::min (1.0, std::max (0.0, d));
        }
        for (int i = 0; i < kNumParams; i++) ps[i] = pn[i];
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
    double pn[kNumParams];     // Zielwerte (GUI/Host)
    double ps[kNumParams];     // geglättete Werte
    double sr = 44100.0;
    unsigned long long counter = 0;

    void handle (const Event& e)
    {
        if (e.type == Event::kNoteOnEvent)
        {
            Voice* t = nullptr;
            for (auto& x : v) if (x.st == Voice::Idle) { t = &x; break; }
            if (!t) { t = &v[0]; for (auto& x : v) if (x.age < t->age) t = &x; }
            t->pitch = e.noteOn.pitch; t->ch = e.noteOn.channel;
            t->noteId = e.noteOn.noteId; t->tuning = e.noteOn.tuning;
            t->vel = e.noteOn.velocity;
            t->released = false; t->level = 0.f; t->relStart = 0.f; t->st = Voice::A;
            t->phase = 0; t->ic1 = t->ic2 = 0; t->age = ++counter;
            t->semis = t->pitch + t->tuning / 100.0;                 // mikrotonale Tonhöhe
            double freq = 440.0 * std::pow (2.0, (t->semis - 69.0) / 12.0);
            t->dt = freq / sr;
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
                best->relStart = best->level;
                best->st = Voice::R;
            }
        }
    }

    void updateSmooth (int32 len)
    {
        double coef = 1.0 - std::exp (-(double)len / (sr * 0.02));
        for (int i = 0; i < kNumParams; i++)
        {
            if (i == kWave || i == kHarmonics) ps[i] = pn[i];
            else ps[i] += (pn[i] - ps[i]) * coef;
        }
    }

    void prepare (Voice& x, const Params& lp)
    {
        double fc = lp.cutoff * std::pow (2.0, (x.semis - 60.0) / 12.0 * lp.kf);   // Keyfollow
        fc = std::min (std::max (fc, 20.0), 0.45 * sr);
        double g = std::tan (3.14159265358979 * fc / sr), k = 1.0 / 0.707;
        x.a1 = 1.0 / (1.0 + g * (g + k)); x.a2 = g * x.a1; x.a3 = g * x.a2;

        if (lp.wave == kNumWaves - 1)
        {
            double freq = x.dt * sr;
            int maxH = std::max (1, (int)std::floor (0.45 * sr / freq));
            x.nh = std::min (lp.harm, maxH);
            double sum = 0.0;
            for (int h = 1; h <= x.nh; h++)
            {
                double a = std::pow ((double)h, -lp.tilt);   // 1/n^p
                if (h > 1)
                {
                    bool even = (h % 2) == 0;
                    if (even && lp.oddEven < 0.0) a *= 1.0 + lp.oddEven;
                    if (!even && lp.oddEven > 0.0) a *= 1.0 - lp.oddEven;
                }
                x.amp[h - 1] = a;
                sum += a * a;
            }
            double sc = 1.0 / std::sqrt (sum);
            for (int h = 0; h < x.nh; h++) x.amp[h] *= sc;
        }
    }

    void render (AudioBusBuffers& out, int32 from, int32 to)
    {
        updateSmooth (to - from);
        Params lp = fromNorm (ps);
        float gain = std::pow (10.f, lp.gain / 20.f);
        float* L = out.channelBuffers32[0];
        float* R = out.numChannels > 1 ? out.channelBuffers32[1] : nullptr;
        for (auto& x : v)
        {
            if (x.st == Voice::Idle) continue;
            prepare (x, lp);
            for (int32 i = from; i < to && x.st != Voice::Idle; i++)
            {
                double t = x.phase, s;
                switch (lp.wave)
                {
                    case 0: s = 2.0 * t - 1.0 - polyBlep (t, x.dt); break;
                    case 1: s = std::sin (6.283185307179586 * t); break;
                    case 2: s = (t < 0.5 ? 1.0 : -1.0) + polyBlep (t, x.dt) - polyBlep (std::fmod (t + 0.5, 1.0), x.dt); break;
                    case 3: s = 2.0 * std::fabs (2.0 * t - 1.0) - 1.0; break;
                    default:
                    {
                        double acc = 0.0;
                        for (int h = 1; h <= x.nh; h++)
                            acc += x.amp[h - 1] * std::sin (6.283185307179586 * h * t);
                        s = acc;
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
                    case Voice::A: x.level += 1.f / (float)(lp.a * sr); if (x.level >= 1.f) { x.level = 1.f; x.st = Voice::D; } break;
                    case Voice::D: x.level -= (1.f - lp.s) / (float)(lp.d * sr); if (x.level <= lp.s) { x.level = lp.s; x.st = Voice::S; } break;
                    case Voice::S: x.level = lp.s; break;
                    case Voice::R: x.level -= x.relStart / (float)(lp.r * sr); if (x.level <= 0.f) { x.level = 0.f; x.st = Voice::Idle; } break;
                    default: break;
                }
                float o = (float)v2 * x.level * x.vel * gain;
                L[i] += o; if (R) R[i] += o;
            }
        }
    }
};

// ---------------- GUI (Win32, GDI, skalierbar) ----------------

#define PINK_BG    RGB (255, 205, 225)
#define PINK_DARK  RGB (190, 40, 120)
#define PINK_LIGHT RGB (255, 238, 246)
#define PINK_TEXT  RGB (110, 10, 65)
#define PINK_TRACK RGB (238, 172, 200)
#define GREY_TEXT  RGB (150, 120, 135)

static HBRUSH pinkBrush ()
{
    static HBRUSH b = CreateSolidBrush (PINK_BG);
    return b;
}

static UINT dpiFor (HWND w)
{
    typedef UINT (WINAPI *Fn) (HWND);
    static Fn f = (Fn)GetProcAddress (GetModuleHandleW (L"user32.dll"), "GetDpiForWindow");
    if (f && w) return f (w);
    HDC dc = GetDC (nullptr);
    int d = GetDeviceCaps (dc, LOGPIXELSX);
    ReleaseDC (nullptr, dc);
    return d > 0 ? (UINT)d : 96;
}

static void paramText (int id, double x, wchar_t* b, size_t n)
{
    switch (id)
    {
        case kAttack: case kDecay: case kRelease: swprintf (b, n, L"%.3f s", timeFromNorm (x)); break;
        case kSustain: swprintf (b, n, L"%.2f", x); break;
        case kCutoff: swprintf (b, n, L"%.0f Hz", cutoffFromNorm (x)); break;
        case kKeyfollow: swprintf (b, n, L"%.2f", x * kMaxKeyfollow); break;
        case kGain: swprintf (b, n, L"%.1f dB", gainFromNorm (x)); break;
        case kHarmonics: swprintf (b, n, L"%d", harmFromNorm (x)); break;
        case kTilt: swprintf (b, n, L"%+.0f%%", (x - 0.5) * 200.0); break;
        case kOddEven: swprintf (b, n, L"%+.0f%%", (x - 0.5) * 200.0); break;
        default: b[0] = 0;
    }
}

struct KnobSpec { int id; const wchar_t* name; int row, col; };
static const KnobSpec kKnobs[kNumKnobs] = {
    { kAttack, L"Attack", 0, 0 }, { kDecay, L"Decay", 0, 1 }, { kSustain, L"Sustain", 0, 2 },
    { kRelease, L"Release", 0, 3 }, { kGain, L"Gain", 0, 4 },
    { kCutoff, L"Cutoff", 1, 0 }, { kKeyfollow, L"Keyfollow", 1, 1 },
    { kHarmonics, L"Harmonics", 1, 2 }, { kTilt, L"Damp / Boost", 1, 3 }, { kOddEven, L"Odd / Even", 1, 4 } };
static const wchar_t* kWaveNames[kNumWaves] = { L"Saw", L"Sine", L"Square", L"Triangle", L"Additive" };

struct ParamSender { virtual void sendParam (int id, double x) = 0; };

class SynthView : public FObject, public IPlugView
{
public:
    SynthView (EditController* c, ParamSender* s) : ctrl (c), sender (s)
    {
        UINT d = dpiFor (nullptr);
        vw = LW * d / 96; vh = LH * d / 96;
    }

    tresult PLUGIN_API isPlatformTypeSupported (FIDString type) SMTG_OVERRIDE
    { return std::strcmp (type, kPlatformTypeHWND) == 0 ? kResultTrue : kResultFalse; }

    tresult PLUGIN_API attached (void* parent, FIDString type) SMTG_OVERRIDE
    {
        if (std::strcmp (type, kPlatformTypeHWND) != 0) return kResultFalse;
        registerClass ();
        UINT d = dpiFor ((HWND)parent);
        vw = LW * d / 96; vh = LH * d / 96;
        hwnd = CreateWindowExW (0, kClass, L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
                                0, 0, vw, vh, (HWND)parent, nullptr, GetModuleHandleW (nullptr), this);
        return hwnd ? kResultTrue : kResultFalse;
    }
    tresult PLUGIN_API removed () SMTG_OVERRIDE
    {
        if (hwnd) { DestroyWindow (hwnd); hwnd = nullptr; }
        return kResultTrue;
    }
    tresult PLUGIN_API onWheel (float) SMTG_OVERRIDE { return kResultFalse; }
    tresult PLUGIN_API onKeyDown (char16, int16, int16) SMTG_OVERRIDE { return kResultFalse; }
    tresult PLUGIN_API onKeyUp (char16, int16, int16) SMTG_OVERRIDE { return kResultFalse; }
    tresult PLUGIN_API getSize (ViewRect* size) SMTG_OVERRIDE
    { if (!size) return kInvalidArgument; *size = ViewRect (0, 0, vw, vh); return kResultTrue; }
    tresult PLUGIN_API onSize (ViewRect* r) SMTG_OVERRIDE
    {
        if (!r) return kResultFalse;
        vw = r->right - r->left; vh = r->bottom - r->top;
        if (hwnd) SetWindowPos (hwnd, nullptr, 0, 0, vw, vh, SWP_NOZORDER | SWP_NOMOVE);
        return kResultTrue;
    }
    tresult PLUGIN_API onFocus (TBool) SMTG_OVERRIDE { return kResultTrue; }
    tresult PLUGIN_API setFrame (IPlugFrame*) SMTG_OVERRIDE { return kResultTrue; }
    tresult PLUGIN_API canResize () SMTG_OVERRIDE { return kResultTrue; }
    tresult PLUGIN_API checkSizeConstraint (ViewRect* r) SMTG_OVERRIDE
    {
        if (!r) return kResultFalse;
        if (r->right - r->left < 420) r->right = r->left + 420;
        if (r->bottom - r->top < 280) r->bottom = r->top + 280;
        return kResultTrue;
    }

    OBJ_METHODS (SynthView, FObject)
    DEFINE_INTERFACES
        DEF_INTERFACE (IPlugView)
    END_DEFINE_INTERFACES (FObject)
    REFCOUNT_METHODS (FObject)

private:
    static constexpr int LW = 600, LH = 400;
    static constexpr const wchar_t* kClass = L"SubSynthViewClass2";
    EditController* ctrl;
    ParamSender* sender;
    HWND hwnd = nullptr;
    int vw = LW, vh = LH;
    double sc = 1.0;
    int offX = 0, offY = 0;
    int dragIdx = -1, dragY = 0;
    double dragStart = 0.0;

    static void registerClass ()
    {
        static bool done = false;
        if (done) return;
        WNDCLASSW wc {};
        wc.style = CS_DBLCLKS;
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
        else if (self)
        {
            switch (m)
            {
                case WM_ERASEBKGND: return 1;
                case WM_PAINT: self->paint (h); return 0;
                case WM_SIZE: InvalidateRect (h, nullptr, FALSE); return 0;
                case WM_LBUTTONDOWN: self->onDown (h, (short)LOWORD (l), (short)HIWORD (l), false); return 0;
                case WM_LBUTTONDBLCLK: self->onDown (h, (short)LOWORD (l), (short)HIWORD (l), true); return 0;
                case WM_MOUSEMOVE: self->onMove ((short)HIWORD (l)); return 0;
                case WM_LBUTTONUP: self->dragIdx = -1; ReleaseCapture (); return 0;
                case WM_MOUSEWHEEL:
                {
                    POINT pt { (short)LOWORD (l), (short)HIWORD (l) };
                    ScreenToClient (h, &pt);
                    self->onWheel2 (pt.x, pt.y, GET_WHEEL_DELTA_WPARAM (w));
                    return 0;
                }
            }
        }
        return DefWindowProcW (h, m, w, l);
    }

    // ---- Layout ----
    void layout (int w, int h)
    {
        sc = std::min (w / (double)LW, h / (double)LH);
        offX = (int)((w - LW * sc) / 2);
        offY = (int)((h - LH * sc) / 2);
    }
    int X (double lx) const { return offX + (int)(lx * sc); }
    int Y (double ly) const { return offY + (int)(ly * sc); }

    void knobGeom (int idx, int& cx, int& cy, int& r) const
    {
        const KnobSpec& k = kKnobs[idx];
        cx = X (25 + k.col * 110 + 55);
        cy = Y (120 + k.row * 135 + 62);
        r = (int)(30 * sc);
    }
    RECT waveRect (int k) const
    {
        RECT rc { X (25 + k * 110), Y (62), X (25 + k * 110 + 100), Y (62 + 36) };
        return rc;
    }
    bool knobEnabled (int idx) const
    {
        int id = kKnobs[idx].id;
        if (id != kHarmonics && id != kTilt && id != kOddEven) return true;
        return (int)(ctrl->getParamNormalized (kWave) * (kNumWaves - 1) + 0.5) == kNumWaves - 1;
    }
    int hitKnob (int mx, int my) const
    {
        for (int i = 0; i < kNumKnobs; i++)
        {
            int cx, cy, r; knobGeom (i, cx, cy, r);
            double dx = mx - cx, dy = my - cy, rr = r * 1.25;
            if (dx * dx + dy * dy <= rr * rr) return i;
        }
        return -1;
    }
    int hitWave (int mx, int my) const
    {
        for (int k = 0; k < kNumWaves; k++)
        {
            RECT rc = waveRect (k);
            if (mx >= rc.left && mx <= rc.right && my >= rc.top && my <= rc.bottom) return k;
        }
        return -1;
    }

    // ---- Interaktion ----
    void apply (int i, double x)
    {
        x = std::min (1.0, std::max (0.0, x));
        ctrl->beginEdit (i);
        ctrl->setParamNormalized (i, x);
        ctrl->performEdit (i, x);
        if (sender) sender->sendParam (i, x);
        ctrl->endEdit (i);
        if (hwnd) InvalidateRect (hwnd, nullptr, FALSE);
    }
    static double snapHarm (double x) { return std::floor (x * (kMaxHarm - 1) + 0.5) / (kMaxHarm - 1); }

    void onDown (HWND h, int mx, int my, bool dbl)
    {
        int k = hitKnob (mx, my);
        if (k >= 0 && knobEnabled (k))
        {
            int id = kKnobs[k].id;
            if (dbl) { apply (id, defaultNorm (id)); return; }
            dragIdx = k; dragY = my; dragStart = ctrl->getParamNormalized (id);
            SetCapture (h);
            return;
        }
        int wv = hitWave (mx, my);
        if (wv >= 0) apply (kWave, wv / (double)(kNumWaves - 1));
    }
    void onMove (int my)
    {
        if (dragIdx < 0) return;
        int id = kKnobs[dragIdx].id;
        double x = dragStart + (dragY - my) / (180.0 * sc);
        x = std::min (1.0, std::max (0.0, x));
        if (id == kHarmonics) x = snapHarm (x);
        apply (id, x);
    }
    void onWheel2 (int mx, int my, int delta)
    {
        int k = hitKnob (mx, my);
        if (k < 0 || !knobEnabled (k)) return;
        int id = kKnobs[k].id;
        double steps = delta / 120.0;
        double x = ctrl->getParamNormalized (id);
        x += (id == kHarmonics ? 1.0 / (kMaxHarm - 1) : 0.02) * steps;
        if (id == kHarmonics) x = snapHarm (x);
        apply (id, x);
    }

    // ---- Zeichnen ----
    HFONT mkFont (int logicalPx, bool bold) const
    {
        return CreateFontW (-(int)(logicalPx * sc + 0.5), 0, 0, 0, bold ? FW_BOLD : FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                            DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    }

    void paint (HWND h)
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint (h, &ps);
        RECT rc; GetClientRect (h, &rc);
        int w = rc.right, hh = rc.bottom;
        if (w <= 0 || hh <= 0) { EndPaint (h, &ps); return; }
        layout (w, hh);

        HDC mem = CreateCompatibleDC (dc);
        HBITMAP bmp = CreateCompatibleBitmap (dc, w, hh);
        HGDIOBJ oldBmp = SelectObject (mem, bmp);
        FillRect (mem, &rc, pinkBrush ());
        SetBkMode (mem, TRANSPARENT);

        HFONT fTitle = mkFont (32, true), fSmall = mkFont (14, false), fBtn = mkFont (15, true);

        HGDIOBJ oldFont = SelectObject (mem, fTitle);
        SetTextColor (mem, PINK_TEXT);
        RECT tr { X (25), Y (8), X (400), Y (52) };
        DrawTextW (mem, L"SunnyBoy", -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        // Wellenform-Tasten
        int curWave = (int)(ctrl->getParamNormalized (kWave) * (kNumWaves - 1) + 0.5);
        SelectObject (mem, fBtn);
        for (int k = 0; k < kNumWaves; k++)
        {
            RECT b = waveRect (k);
            bool sel = k == curWave;
            HBRUSH br = CreateSolidBrush (sel ? PINK_DARK : PINK_LIGHT);
            HPEN pen = CreatePen (PS_SOLID, std::max (1, (int)(2 * sc)), PINK_DARK);
            HGDIOBJ ob = SelectObject (mem, br), op = SelectObject (mem, pen);
            int rad = (int)(14 * sc);
            RoundRect (mem, b.left, b.top, b.right, b.bottom, rad, rad);
            SelectObject (mem, ob); SelectObject (mem, op);
            DeleteObject (br); DeleteObject (pen);
            SetTextColor (mem, sel ? RGB (255, 255, 255) : PINK_TEXT);
            DrawTextW (mem, kWaveNames[k], -1, &b, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }

        // Drehregler
        for (int i = 0; i < kNumKnobs; i++)
        {
            const KnobSpec& k = kKnobs[i];
            int cx, cy, r; knobGeom (i, cx, cy, r);
            double x = ctrl->getParamNormalized (k.id);
            bool en = knobEnabled (i);

            auto P = [&] (double deg, int R, int& px, int& py)
            {
                double a = deg * 3.14159265358979 / 180.0;
                px = cx + (int)std::lround (R * std::sin (a));
                py = cy - (int)std::lround (R * std::cos (a));
            };
            int xa, ya, xc, yc, xb, yb;
            P (-135.0, r, xa, ya); P (135.0, r, xc, yc);
            double theta = -135.0 + 270.0 * x;
            P (theta, r, xb, yb);

            int pw = std::max (2, (int)(6 * sc));
            HPEN trackPen = CreatePen (PS_SOLID, pw, en ? PINK_TRACK : RGB (225, 205, 215));
            HGDIOBJ op = SelectObject (mem, trackPen);
            Arc (mem, cx - r, cy - r, cx + r, cy + r, xc, yc, xa, ya);
            SelectObject (mem, op); DeleteObject (trackPen);

            if (x > 0.003)
            {
                HPEN valPen = CreatePen (PS_SOLID, pw, en ? PINK_DARK : GREY_TEXT);
                op = SelectObject (mem, valPen);
                Arc (mem, cx - r, cy - r, cx + r, cy + r, xb, yb, xa, ya);
                SelectObject (mem, op); DeleteObject (valPen);
            }

            int rb = (int)(r * 0.68);
            HBRUSH body = CreateSolidBrush (en ? PINK_LIGHT : RGB (240, 228, 234));
            HPEN bodyPen = CreatePen (PS_SOLID, std::max (1, (int)(2 * sc)), en ? PINK_DARK : GREY_TEXT);
            HGDIOBJ ob = SelectObject (mem, body); op = SelectObject (mem, bodyPen);
            Ellipse (mem, cx - rb, cy - rb, cx + rb, cy + rb);
            SelectObject (mem, ob); SelectObject (mem, op);
            DeleteObject (body); DeleteObject (bodyPen);

            int x1, y1, x2, y2;
            P (theta, (int)(rb * 0.25), x1, y1); P (theta, (int)(rb * 0.92), x2, y2);
            HPEN ind = CreatePen (PS_SOLID, std::max (2, (int)(3 * sc)), en ? PINK_DARK : GREY_TEXT);
            op = SelectObject (mem, ind);
            MoveToEx (mem, x1, y1, nullptr); LineTo (mem, x2, y2);
            SelectObject (mem, op); DeleteObject (ind);

            SelectObject (mem, fSmall);
            SetTextColor (mem, en ? PINK_TEXT : GREY_TEXT);
            RECT nameR { X (25 + k.col * 110), Y (120 + k.row * 135), X (25 + k.col * 110 + 110), Y (120 + k.row * 135 + 20) };
            DrawTextW (mem, k.name, -1, &nameR, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            wchar_t b[64]; paramText (k.id, x, b, 64);
            RECT valR { nameR.left, Y (120 + k.row * 135 + 102), nameR.right, Y (120 + k.row * 135 + 124) };
            DrawTextW (mem, b, -1, &valR, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }

        SelectObject (mem, oldFont);
        DeleteObject (fTitle); DeleteObject (fSmall); DeleteObject (fBtn);
        BitBlt (dc, 0, 0, w, hh, mem, 0, 0, SRCCOPY);
        SelectObject (mem, oldBmp);
        DeleteObject (bmp); DeleteDC (mem);
        EndPaint (h, &ps);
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
        const TChar* nm[] = { u"", u"Attack", u"Decay", u"Sustain", u"Release", u"Cutoff", u"Keyfollow", u"Gain",
                              u"Harmonics", u"Damp Boost", u"Odd Even" };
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

BEGIN_FACTORY_DEF ("SunnyBoy", "https://example.com", "mailto:none@example.com")
    DEF_CLASS2 (INLINE_UID_FROM_FUID (ProcUID), PClassInfo::kManyInstances, kVstAudioEffectClass,
                "SunnyBoy", Vst::kDistributable, "Instrument|Synth", "0.5.0", "VST 3.7", SynthProcessor::createInstance)
    DEF_CLASS2 (INLINE_UID_FROM_FUID (CtrlUID), PClassInfo::kManyInstances, kVstComponentControllerClass,
                "SunnyBoy Controller", 0, "", "0.5.0", "VST 3.7", SynthController::createInstance)
END_FACTORY
