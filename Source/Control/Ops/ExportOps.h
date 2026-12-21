// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "JobSkeleton.h"

#include <string>

namespace OpenTune {

class ControlMethodTable;

namespace StandaloneMediaOperations {
struct ExportWavInfo;
}

/** The result of a succeeded export job: the write envelope of the file the job wrote (effective, without an
    upstream undo, which the envelope marks IRREVERSIBLE) followed by the export's own fields in protocol order
    (path, sampleRateHz, channelCount, sampleFormat, durationSec, startTimelineSec, contents, dryContents,
    processing). */
ControlJobResult controlExportSuccessResult(ControlOpContext& context, const std::string& outputPath,
                                            const StandaloneMediaOperations::ExportWavInfo& info,
                                            double startTimelineSec, JsonValue contents, JsonValue dryContents,
                                            JsonValue processing);

/** Registers export.start (capability export.v1): exports the arrangement or a clip to a WAV file in a job
    of kind export. */
void registerExportOps(ControlMethodTable& table);

} // namespace OpenTune
