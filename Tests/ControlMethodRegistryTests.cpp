// SPDX-License-Identifier: AGPL-3.0-or-later
#include "Control/Ops/OpsRegistry.h"
#include "TestAssert.h"

#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace OpenTune;

void testMethodRegistry()
{
    struct ExpectedMethod
    {
        const char* name;
        const char* capability;
        bool write = false;
        bool mainThread = true;
    };
    const ExpectedMethod expected[] = {
        {"session.hello", "session.v1", false, false},
        {"session.info", "session.v1"},
        {"project.get", "read.v1"},
        {"content.getNotes", "read.v1"},
        {"content.getPitchCurve", "read.v1"},
        {"content.segmentNotes", "read.v1"},
        {"content.getDetails", "read.v1"},
        {"transport.get", "read.v1"},
        {"prefs.get", "read.v1"},
        {"app.getLog", "read.v1", false, false},
        {"job.get", "jobs.v1"},
        {"job.cancel", "jobs.v1", true},
        {"import.start", "import.v1", true},
        {"export.start", "export.v1", true},
        {"ui.getState", "ui.bridge"},
        {"ui.dismiss", "ui.bridge", true},
        {"content.setKey", "edit.v1", true},
        {"content.autoTune", "edit.v1", true},
        {"content.editNotes", "edit.v1", true},
        {"content.setPitchShift", "edit.v1", true},
        {"edit.getHistory", "history.v1"},
        {"edit.undo", "history.v1", true},
        {"edit.redo", "history.v1", true},
        {"content.shiftTiming", "timing.v1", true},
        {"content.editTimeGrid", "timing.v1", true},
        {"transport.control", "transport.v1", true},
        {"transport.setTempo", "transport.v1", true},
        {"transport.setLoop", "transport.v1", true},
        {"arrangement.edit", "arrangement.v1", true},
        {"arrangement.copy", "arrangement.v1", true},
        {"track.set", "tracks.v1", true},
        {"track.add", "tracks.v1", true},
        {"track.duplicate", "tracks.v1", true},
        {"track.delete", "tracks.v1", true},
        {"ui.setSelection", "ui.bridge", true},
        {"ui.setWorkspace", "ui.workspace", true},
        {"project.save", "project.io", true},
        {"project.saveAs", "project.io", true},
        {"project.open", "project.io", true},
        {"project.clearRecent", "project.io", true},
        {"project.saveCopy", "project.copy", true},
        {"prefs.set", "prefs.write", true},
        {"audio.get", "audio.device"},
        {"audio.set", "audio.device", true},
        {"app.quit", "app.quit", true},
    };
    ControlMethodTable table;
    check(table.capabilities().empty(), "an empty registry advertises no capabilities");
    registerControlMethods(table);
    for (const auto& entry : expected) {
        const auto* method = table.find(entry.name);
        if (!check(method != nullptr, entry.name))
            continue;
        check(method->capabilities.front() == entry.capability, "registered method retains protocol capability");
        check(method->mainThread == entry.mainThread && method->write == entry.write,
              "registered method retains thread and write semantics");
        const bool hello = std::string_view(entry.name) == "session.hello";
        check(static_cast<bool>(method->checkHello) == hello && static_cast<bool>(method->parse) == !hello,
              "handshake and ordinary parameter handlers match their registration");
        check(static_cast<bool>(method->run) == entry.mainThread
                  && static_cast<bool>(method->runOffMainThread) == (!entry.mainThread && !hello),
              "each method carries exactly its original execution handler");
    }
    const std::vector<std::string> expectedCapabilities = {
        "session.v1", "read.v1", "jobs.v1", "import.v1", "export.v1", "ui.bridge", "ui.onboardingClose",
        "ui.workspace", "edit.v1", "history.v1", "timing.v1", "transport.v1", "arrangement.v1", "tracks.v1",
        "project.io", "project.copy", "prefs.write", "audio.device", "app.quit",
    };
    check(table.capabilities() == expectedCapabilities, "all 19 advertised capabilities retain their wire order");
    check(table.find("session.hello")->checkHello == controlCheckHello,
          "the registered handshake uses the original credential validator");
    check(table.find("ui.dismiss")->capabilities == std::vector<std::string>{"ui.bridge", "ui.onboardingClose"},
          "onboarding close is declared by its implementing method");
    check(table.find("unknown.method") == nullptr && table.find("Session.info") == nullptr,
          "indexed lookup preserves exact method-name matching");
    auto rejects = [&](ControlMethod method) {
        try {
            table.add(std::move(method));
            return false;
        } catch (const std::logic_error&) {
            return true;
        }
    };
    check(rejects(*table.find("session.info")), "duplicate method names fail registration in every build");
    auto invalid = *table.find("session.info");
    invalid.name = "missing.capability";
    invalid.capabilities.clear();
    check(rejects(invalid), "a handler without a capability fails registration");
    invalid.capabilities = {"session.v1"};
    invalid.mainThread = false;
    check(rejects(invalid), "a handler on the wrong thread fails registration");
    invalid.mainThread = true;
    invalid.run = nullptr;
    check(rejects(invalid), "a capability without a handler fails registration");
    check(table.capabilities() == expectedCapabilities, "rejected registrations preserve derived capabilities");
}

} // namespace

int main()
{
    testMethodRegistry();
    return failures == 0 ? 0 : 1;
}
