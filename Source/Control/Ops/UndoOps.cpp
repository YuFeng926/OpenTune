// SPDX-License-Identifier: AGPL-3.0-or-later
#include "UndoOps.h"

#include "EditSupport.h"
#include "OpsSupport.h"
#include "WriteEnvelope.h"

#include "Standalone/StandaloneUiControl.h"
#include "Control/Edit/ControlUndoId.h"
#include "PluginProcessor.h"
#include "Utils/UndoManager.h"

#include <algorithm>

namespace OpenTune {

namespace {

struct StepParams
{
    std::optional<std::string> expectedUndoId;
    bool force = false;
};

/** An undoId has the form u:<8 lowercase hexadecimal digits>:<seq from 1>. */
bool isUndoId(const std::string& text)
{
    if (text.size() < 12 || text.compare(0, 2, "u:") != 0 || text[10] != ':' || text[11] == '0')
        return false;
    const auto hex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); };
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    return std::all_of(text.begin() + 2, text.begin() + 10, hex) && std::all_of(text.begin() + 11, text.end(), digit);
}

/** With force true expectedUndoId is neither parsed nor checked; without it, it is required. */
bool parseStepParams(const JsonValue& params, StepParams& out, std::string& why)
{
    ControlParamReader reader(params);
    if (!reader.onlyMembers({"expectedUndoId", "force"})) {
        why = reader.why();
        return false;
    }
    if (const JsonValue* force = reader.member("force")) {
        if (!force->isBoolean()) {
            why = "force must be a boolean";
            return false;
        }
        out.force = force->asBoolean();
    }
    if (out.force)
        return true;
    const JsonValue* expected = reader.member("expectedUndoId");
    if (expected == nullptr || !expected->isString() || !isUndoId(expected->text())) {
        why = "expectedUndoId is required without force and must be an undoId";
        return false;
    }
    out.expectedUndoId = expected->text();
    return true;
}

JsonValue entryJson(const std::string& instanceShort, const UndoAction& action, std::uint64_t entryId,
                    UndoOrigin origin)
{
    auto json = JsonValue::object();
    json.appendMember("undoId", JsonValue::string(controlUndoId(instanceShort, entryId)));
    json.appendMember("description", controlJsonText(action.getDescription().toStdString(), 200));
    json.appendMember("origin", JsonValue::string(origin == UndoOrigin::Control ? "control" : "ui"));
    json.appendMember("unsafe", JsonValue::boolean(false));
    return json;
}

Result<JsonValue> runGetHistory(ControlOpContext& context, const ControlNoParams&)
{
    // UndoManager::peekUndo() / peekRedo() / size() / cursor(): the read hook on OpenTune's history.
    auto& manager = context.processor().getUndoManager();
    auto json = JsonValue::object();
    json.appendMember("canUndo", JsonValue::boolean(manager.canUndo()));
    json.appendMember("canRedo", JsonValue::boolean(manager.canRedo()));
    json.appendMember("undoCount", JsonValue::integer(manager.cursor()));
    json.appendMember("redoCount", JsonValue::integer(manager.size() - manager.cursor()));
    const auto* undoTop = manager.peekUndo();
    const auto* redoTop = manager.peekRedo();
    const int undoIndex = manager.cursor() - 1;
    const int redoIndex = manager.cursor();
    json.appendMember("undoTop", undoTop != nullptr
                                     ? entryJson(context.instanceShort(), *undoTop, manager.entryIdAt(undoIndex),
                                                 manager.entryOriginAt(undoIndex))
                                     : JsonValue());
    json.appendMember("redoTop", redoTop != nullptr
                                     ? entryJson(context.instanceShort(), *redoTop, manager.entryIdAt(redoIndex),
                                                 manager.entryOriginAt(redoIndex))
                                     : JsonValue());
    auto result = JsonValue::object();
    result.appendMember("asOf", controlAsOf(controlArrangementRevision(context), {}));
    result.appendMember("derived", JsonValue::array());
    result.appendMember("history", std::move(json));
    return result;
}

bool isEmptyDiff(const ControlWorldVersions& before, const ControlWorldVersions& after)
{
    const auto diff = controlRevisionDiff(before, after);
    const JsonValue* arrangement = diff.find("arrangement");
    const JsonValue* trackState = diff.find("trackState");
    const JsonValue* contents = diff.find("contents");
    return arrangement != nullptr && arrangement->isNull() && trackState != nullptr && trackState->isNull()
           && contents != nullptr && contents->size() == 0;
}

/** Runs edit.undo (undo true) or edit.redo. */
Result<JsonValue> runStep(ControlOpContext& context, const StepParams& params, bool undo)
{
    const char* const what = undo ? "undo" : "redo";
    if (auto busy = controlCheckBusy(context))
        return *busy;
    auto* bridge = context.bridge();
    if (bridge == nullptr)
        return controlOpError("UNSUPPORTED", "no_editor_window", "undo and redo run through the editor command");

    auto& manager = context.processor().getUndoManager();
    std::optional<ControlEditState> before;
    std::optional<ControlWriteEnvelope> envelope;
    std::optional<Error> refusal;
    int index = 0;
    UndoAction* selectedTop = nullptr;
    auto* applied = bridge->performUndoRedo(undo, [&](UndoAction* top) {
        if (top == nullptr) {
            refusal = controlOpError("UNDO_CONFLICT", "history_empty", std::string("there is nothing to ") + what);
            return false;
        }
        // The entry keeps its position in the history: after an undo it is the top of the redo history.
        index = undo ? manager.cursor() - 1 : manager.cursor();
        if (!params.force) {
            const auto expected = controlParseUndoId(*params.expectedUndoId, context.instanceShort());
            if (!expected || *expected != manager.entryIdOf(top)) {
                refusal = controlOpError("UNDO_CONFLICT", "top_mismatch",
                                         std::string("the top of the ") + what
                                             + " history is not the expected entry; the history changed since it was read");
                return false;
            }
        }
        selectedTop = top;
        before.emplace(controlCaptureEditState(context));
        envelope.emplace(context);
        return true;
    });
    if (applied == nullptr) {
        if (refusal)
            return *refusal;
        return controlOpError("UNDO_CONFLICT", "history_empty", std::string("there is nothing to ") + what);
    }
    jassert(applied == selectedTop);
    jassert((undo ? manager.peekRedo() : manager.peekUndo()) == applied);
    const auto entryId = manager.entryIdAt(index);
    jassert(entryId == manager.entryIdOf(applied) && entryId != 0);
    const auto undoId = controlUndoId(context.instanceShort(), entryId);
    const auto after = controlCaptureEditState(context);
    controlDescribeEffect(context, *before, after, *envelope);
    const bool emptyDiff = isEmptyDiff(before->versions, after.versions);
    if (emptyDiff)
        envelope->addWarning("UNDO_NO_EFFECT");
    auto revertParams = JsonValue::object();
    revertParams.appendMember("expectedUndoId", JsonValue::string(undoId));
    envelope->setNotUndoable("ui_parity",
                             controlRevertRecipe(undo ? "edit.redo" : "edit.undo", std::move(revertParams)));
    auto result = envelope->committed(context);
    result.appendMember("entry", entryJson(context.instanceShort(), *applied, entryId, manager.entryOriginAt(index)));
    return result;
}

Result<JsonValue> runUndo(ControlOpContext& context, const StepParams& params)
{
    return runStep(context, params, true);
}

Result<JsonValue> runRedo(ControlOpContext& context, const StepParams& params)
{
    return runStep(context, params, false);
}

} // namespace

void registerUndoOps(ControlMethodTable& table)
{
    table.add(controlReadMethod<ControlNoParams>("edit.getHistory", controlParseNoParams, runGetHistory));
    table.add(controlWriteMethod<StepParams>("edit.undo", parseStepParams, runUndo));
    table.add(controlWriteMethod<StepParams>("edit.redo", parseStepParams, runRedo));
}

} // namespace OpenTune
