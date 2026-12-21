// Return notification IPC contract: the Standalone editor connects to the
// localhost listener whose port the plugin wrote into the session directory
// and sends "returned". Missing endpoints fail without any polling fallback.

#include "PluginProcessor.h"
#include "Plugin/Capture/CaptureSession.h"
#include "Utils/ExternalEditSession.h"

#include <juce_events/juce_events.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace OpenTune
{
struct PluginProcessorExternalEditReturnTestAccess
{
    static void setSession(OpenTuneAudioProcessor& processor,
                           const juce::File& directory,
                           ContentKey key)
    {
        processor.externalEditSessionDir_ = directory;
        processor.externalEditContentKey_ = key;
    }
};
} // namespace OpenTune

namespace OpenTuneTest {

bool runExternalEditReturnNotifyTest()
{
    bool ok = false;
    {
        juce::ScopedJuceInitialiser_GUI juceInitialiser;
        const auto directory =
            juce::File::getSpecialLocation(juce::File::currentExecutableFile)
                .getParentDirectory()
                .getChildFile("ot-test-data")
                .getChildFile("OpenTuneReturnNotifyTest_"
                              + juce::String::toHexString(juce::Time::currentTimeMillis()));

        struct State
        {
            std::mutex mutex;
            std::condition_variable condition;
            bool received = false;
            std::string message;
        };

        struct Connection final : juce::InterprocessConnection
        {
            explicit Connection(State& stateIn)
                : juce::InterprocessConnection(false), state(stateIn) {}
            ~Connection() override
            {
                disconnect(4000, juce::InterprocessConnection::Notify::no);
            }
            void connectionMade() override {}
            void connectionLost() override {}
            void messageReceived(const juce::MemoryBlock& data) override
            {
                {
                    std::lock_guard<std::mutex> lock(state.mutex);
                    state.message = data.toString().toStdString();
                    state.received = true;
                }
                state.condition.notify_all();
            }
            State& state;
        };

        struct TestServer final : juce::InterprocessConnectionServer
        {
            ~TestServer() override
            {
                stop();
                for (auto* connection : connections)
                    delete connection;
            }
            juce::InterprocessConnection* createConnectionObject() override
            {
                auto* connection = new Connection(state);
                std::lock_guard<std::mutex> lock(connectionsMutex);
                connections.push_back(connection);
                return connection;
            }
            State state;
            std::mutex connectionsMutex;
            std::vector<Connection*> connections;
        };

        if (directory.createDirectory()) {
            {
                TestServer server;
                int port = -1;
                for (int attempt = 0; attempt < 8 && port <= 0; ++attempt) {
                    const int candidate =
                        49152 + juce::Random::getSystemRandom().nextInt(65536 - 49152);
                    if (server.beginWaitingForSocket(candidate, "127.0.0.1"))
                        port = server.getBoundPort();
                }
                if (port > 0) {
                    const bool wrote = OpenTune::ExternalEditSession::writeReturnEndpoint(directory, port);
                    const bool fileOk = OpenTune::ExternalEditSession::returnEndpointFile(directory).existsAsFile();
                    const bool sent = wrote && OpenTune::ExternalEditSession::notifyReturned(directory);
                    if (wrote && fileOk && sent) {
                        std::unique_lock<std::mutex> lock(server.state.mutex);
                        const bool received = server.state.condition.wait_for(
                            lock, std::chrono::seconds(2),
                            [&] { return server.state.received; });
                        ok = received && server.state.message == "returned";
                    }
                }
            }
            // Missing/invalid endpoint: notification fails with no listener, no polling.
            OpenTune::ExternalEditSession::returnEndpointFile(directory).deleteFile();
            ok = ok && !OpenTune::ExternalEditSession::notifyReturned(directory);
            ok = ok && !OpenTune::ExternalEditSession::writeReturnEndpoint(directory, 0);
            directory.deleteRecursively();
        }
    }
    if (!ok)
        std::fputs("ExternalEditReturnNotifyTests: FAIL\n", stderr);
    return ok;
}

struct StandaloneOverrideGuard
{
    StandaloneOverrideGuard()
        : previous(juce::SystemStats::getEnvironmentVariable("OPENTUNE_STANDALONE", {}))
    {
#if JUCE_WINDOWS
        _putenv_s("OPENTUNE_STANDALONE", "");
#else
        unsetenv("OPENTUNE_STANDALONE");
#endif
    }
    ~StandaloneOverrideGuard()
    {
#if JUCE_WINDOWS
        _putenv_s("OPENTUNE_STANDALONE", previous.isEmpty() ? "" : previous.toRawUTF8());
#else
        if (previous.isEmpty())
            unsetenv("OPENTUNE_STANDALONE");
        else
            setenv("OPENTUNE_STANDALONE", previous.toRawUTF8(), 1);
#endif
    }
    juce::String previous;
};

// Corrupt return keeps the session open; requesting external edit again rechecks
// the returned files, applies the repaired result, then opens a fresh session.
bool runExternalEditRetryOnRequestTest()
{
    bool ok = false;
    {
        StandaloneOverrideGuard standaloneGuard;
        juce::ScopedJuceInitialiser_GUI juceInitialiser;
        const auto directory =
            juce::File::getSpecialLocation(juce::File::currentExecutableFile)
                .getParentDirectory()
                .getChildFile("ot-test-data")
                .getChildFile("OpenTuneReturnRetryTest_"
                              + juce::String::toHexString(juce::Time::currentTimeMillis()));

        if (directory.createDirectory()) {
            {
                auto processor = std::make_unique<OpenTune::OpenTuneAudioProcessor>();
                processor->setRateAndBufferSizeDetails(48000.0, 512);
                processor->prepareToPlay(48000.0, 512);
                if (auto* session = processor->getCaptureSession()) {
                    OpenTune::ContentState state;
                    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, 128);
                    audio->clear();
                    state.audioBuffer = audio;
                    state.sampleRate = 48000.0;
                    const auto id = session->testInjectSegment(
                        std::move(state), OpenTune::Capture::SegmentState::Edited,
                        0.0, 128.0 / 48000.0, 1, 48000.0);
                    const OpenTune::ContentKey key{
                        OpenTune::DomainKind::RegularVST3Capture, id, 0};
                    const auto initial = processor->getContentSnapshot(key);
                    if (initial != nullptr && initial->audioBuffer != nullptr
                        && OpenTune::ExternalEditSession::writeSession(directory, key, *initial)) {
                        OpenTune::EditableContentSnapshot validReturn = *initial;
                        OpenTune::Note note;
                        note.startTime = 0.0;
                        note.endTime = 128.0 / 48000.0;
                        note.pitch = 69.0f;
                        validReturn.notes = {note};
                        OpenTune::PitchCorrectionSegment correction;
                        correction.startFrame = 0;
                        correction.endFrame = 128;
                        correction.f0Data.assign(128, 110.0f);
                        validReturn.pitchCurve = std::make_shared<OpenTune::PitchCurveSnapshot>(
                            std::vector<float>(128, 220.0f),
                            std::vector<float>(128, 0.5f),
                            std::vector<OpenTune::PitchCorrectionSegment>{correction},
                            1, 48000.0);

                        if (OpenTune::ExternalEditSession::writeReturn(directory, validReturn)) {
                            const auto corruptWritten =
                                directory.getChildFile("curve.bin").replaceWithText("OTC1broken");
                            const auto corruptCheck =
                                OpenTune::ExternalEditSession::checkReturned(directory);
                            OpenTune::PluginProcessorExternalEditReturnTestAccess::setSession(
                                *processor, directory, key);
                            const auto before = processor->getContentSnapshot(key);
                            bool step1 = corruptWritten
                                && corruptCheck.result
                                       == OpenTune::ExternalCurveCheckResult::CorruptCurve
                                && before != nullptr;
                            if (step1) {
                                const bool launchRequested =
                                    processor->externalEditLaunchRequested(key, *before);
                                const auto afterCorrupt = processor->getContentSnapshot(key);
                                step1 = launchRequested
                                    && processor->externalEditSessionActive()
                                    && processor->getExternalEditAppliedCount() == 0
                                    && afterCorrupt != nullptr
                                    && afterCorrupt->contentRevision == before->contentRevision
                                    && afterCorrupt->notesRevision == before->notesRevision;
                            }

                            bool step2 = false;
                            if (step1) {
                                const bool repaired =
                                    OpenTune::ExternalEditSession::writeReturn(directory, validReturn);
                                const auto fixedCheck =
                                    OpenTune::ExternalEditSession::checkReturned(directory);
                                if (repaired
                                    && fixedCheck.result == OpenTune::ExternalCurveCheckResult::Ok) {
                                    const auto preApply = processor->getContentSnapshot(key);
                                    if (preApply != nullptr)
                                        processor->externalEditLaunchRequested(key, *preApply);
                                    const auto applied = processor->getContentSnapshot(key);
                                    step2 = processor->getExternalEditAppliedCount() == 1
                                        && !processor->externalEditSessionActive()
                                        && applied != nullptr
                                        && applied->notes.size() == 1
                                        && std::abs(applied->notes.front().pitch - 69.0f) < 1e-5f
                                        && applied->pitchCurve != nullptr
                                        && applied->pitchCurve->getCorrectionSegments().size() == 1
                                        && applied->pitchCurve->getCorrectionSegments()
                                               .front().f0Data.front() == 110.0f;
                                }
                            }
                            ok = step1 && step2;
                        }
                    }
                }
                processor->releaseResources();
                processor.reset();
            }
            directory.deleteRecursively();
        }
    }
    if (!ok)
        std::fputs("ExternalEditRetryOnRequestTests: FAIL\n", stderr);
    return ok;
}

} // namespace OpenTuneTest
