#include <juce_audio_processors/juce_audio_processors.h>

class LoggerProcessor : public juce::AudioProcessor
{
public:
    LoggerProcessor() : AudioProcessor (BusesProperties().withOutput ("Out", juce::AudioChannelSet::stereo(), true))
    {
        file = juce::File::getSpecialLocation (juce::File::userDesktopDirectory).getChildFile ("MuseScoreMidiLog.txt");
        file.appendText ("--- Logger geladen " + juce::Time::getCurrentTime().toString (true, true) + " ---\n");
    }
    void prepareToPlay (double, int) override {}
    void releaseResources() override {}
    void processBlock (juce::AudioBuffer<float>& b, juce::MidiBuffer& m) override
    {
        b.clear();
        juce::String out;
        for (const auto meta : m)
        {
            auto msg = meta.getMessage();
            out << juce::Time::getMillisecondCounter() << " ms | pos " << meta.samplePosition
                << " | ch " << msg.getChannel() << " | " << msg.getDescription();
            if (msg.isPitchWheel())
                out << " | bend=" << (msg.getPitchWheelValue() - 8192) / 8192.0 << " (x Range = Halbtöne)";
            out << "\n";
        }
        if (out.isNotEmpty()) file.appendText (out);
    }
    juce::AudioProcessorEditor* createEditor() override { return new juce::GenericAudioProcessorEditor (*this); }
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "MidiLogger"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}
    void getStateInformation (juce::MemoryBlock&) override {}
    void setStateInformation (const void*, int) override {}
private:
    juce::File file;
};

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new LoggerProcessor(); }
