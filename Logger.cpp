#include "public.sdk/source/vst/vstaudioeffect.h"
#include "public.sdk/source/vst/vsteditcontroller.h"
#include "public.sdk/source/main/pluginfactory.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace Steinberg;
using namespace Steinberg::Vst;

static const FUID ProcUID (0x4D4C4F47, 0x4D494449, 0x50524F43, 0x00000001);
static const FUID CtrlUID (0x4D4C4F47, 0x4D494449, 0x43545252, 0x00000002);

class LoggerProcessor : public AudioEffect
{
public:
    LoggerProcessor () { setControllerClass (CtrlUID); }
    static FUnknown* createInstance (void*) { return (IAudioProcessor*)new LoggerProcessor; }

    tresult PLUGIN_API initialize (FUnknown* context) SMTG_OVERRIDE
    {
        tresult r = AudioEffect::initialize (context);
        if (r != kResultOk) return r;
        addEventInput (STR16 ("Event In"), 16);
        addAudioOutput (STR16 ("Stereo Out"), SpeakerArr::kStereo);
        const char* home = std::getenv ("USERPROFILE");
        std::string base = home ? home : "C:";
        path1 = base + "\\Desktop\\VST3EventLog.txt";
        path2 = base + "\\VST3EventLog.txt";
        writeLine ("--- VST3 Logger geladen ---");
        return kResultOk;
    }

    tresult PLUGIN_API process (ProcessData& data) SMTG_OVERRIDE
    {
        if (data.inputEvents)
        {
            int32 n = data.inputEvents->getEventCount ();
            for (int32 i = 0; i < n; i++)
            {
                Event e;
                if (data.inputEvents->getEvent (i, e) == kResultOk) logEvent (e);
            }
        }
        if (data.numOutputs > 0)
        {
            AudioBusBuffers& out = data.outputs[0];
            for (int32 c = 0; c < out.numChannels; c++)
                if (out.channelBuffers32 && out.channelBuffers32[c])
                    std::memset (out.channelBuffers32[c], 0, data.numSamples * sizeof (float));
            out.silenceFlags = ((uint64)1 << out.numChannels) - 1;
        }
        return kResultOk;
    }

private:
    std::string path1, path2;

    void writeLine (const char* s)
    {
        FILE* f = std::fopen (path1.c_str (), "a");
        if (!f) f = std::fopen (path2.c_str (), "a");
        if (f) { std::fprintf (f, "%s\n", s); std::fclose (f); }
    }

    void logEvent (const Event& e)
    {
        char b[256];
        switch (e.type)
        {
            case Event::kNoteOnEvent:
                std::snprintf (b, sizeof b, "NoteOn  ch=%d pitch=%d tuning=%.3f cents vel=%.3f noteId=%d off=%d",
                    e.noteOn.channel, e.noteOn.pitch, e.noteOn.tuning, e.noteOn.velocity, e.noteOn.noteId, e.sampleOffset);
                break;
            case Event::kNoteOffEvent:
                std::snprintf (b, sizeof b, "NoteOff ch=%d pitch=%d tuning=%.3f cents noteId=%d",
                    e.noteOff.channel, e.noteOff.pitch, e.noteOff.tuning, e.noteOff.noteId);
                break;
            case Event::kNoteExpressionValueEvent:
                std::snprintf (b, sizeof b, "NoteExpression typeId=%u noteId=%d value=%.5f",
                    (unsigned)e.noteExpressionValue.typeId, e.noteExpressionValue.noteId, e.noteExpressionValue.value);
                break;
            case Event::kPolyPressureEvent:
                std::snprintf (b, sizeof b, "PolyPressure pitch=%d pressure=%.3f", e.polyPressure.pitch, e.polyPressure.pressure);
                break;
            case Event::kLegacyMIDICCOutEvent:
                std::snprintf (b, sizeof b, "LegacyMidiCC ctrl=%d ch=%d value=%d value2=%d",
                    e.midiCCOut.controlNumber, e.midiCCOut.channel, e.midiCCOut.value, e.midiCCOut.value2);
                break;
            default:
                std::snprintf (b, sizeof b, "Other event type=%d", (int)e.type);
        }
        writeLine (b);
    }
};

class LoggerController : public EditController
{
public:
    static FUnknown* createInstance (void*) { return (IEditController*)new LoggerController; }
};

bool InitModule () { return true; }
bool DeinitModule () { return true; }

BEGIN_FACTORY_DEF ("Logger", "https://example.com", "mailto:none@example.com")
    DEF_CLASS2 (INLINE_UID_FROM_FUID (ProcUID), PClassInfo::kManyInstances, kVstAudioEffectClass,
                "MidiLogger", Vst::kDistributable, "Instrument", "1.0.0", "VST 3.7", LoggerProcessor::createInstance)
    DEF_CLASS2 (INLINE_UID_FROM_FUID (CtrlUID), PClassInfo::kManyInstances, kVstComponentControllerClass,
                "MidiLogger Controller", 0, "", "1.0.0", "VST 3.7", LoggerController::createInstance)
END_FACTORY
