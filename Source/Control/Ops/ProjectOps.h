// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

namespace OpenTune {

class ControlMethodTable;

/**
 * Registers project.save, project.saveAs, project.open and project.clearRecent (capability project.io) and
 * project.saveCopy (capability project.copy).
 *
 * - project.save, project.saveAs, project.saveCopy and project.open run the product's ProjectOperation as jobs of
 *   kinds projectSave, projectCopy and projectOpen: the message thread prepares (the editor settles its pending edits
 *   and ProjectSession snapshots the project or captures the open admission policy), a worker of the editor's pool
 *   performs the file I/O through ProjectSession::executeSaveToFile (the single atomic write entry, Replace for save
 *   and saveAs and NoReplace for saveCopy) or ProjectSession::prepareOpen, and the message thread commits through
 *   ProjectSession::commitSave or ProjectSession::commitPreparedOpen. This layer owns the protocol checks (path
 *   identity, confirmation, existence, open admission), the job lifecycle and cancellation, and encodes the write
 *   envelope of what the operation committed together with the method's own result fields. Save and copy jobs cannot
 *   be cancelled; an open can be cancelled until its file has been prepared and never saves the project that is open.
 * - project.saveCopy changes no product state (Copy mode writes the new file without changing the project's file,
 *   dirty flag, recent projects, undo history or title): its envelope records the warning NOT_SAVED_IN_PROJECT and
 *   the result names the file written, the project's file and the flag.
 * - project.open reports the media that could not be loaded (ProjectSession::OpenedProjectFacts) as protocol fields
 *   and refreshes the editor through its owner; it fails with UNSAVED_CHANGES unless the caller allowed discarding its
 *   changes and never saves the project that is open.
 * - project.clearRecent clears the list of recent projects through AppPreferences::clearRecentProjects(), the single
 *   command; the preferences notify the recent-projects menu, so no editor is needed.
 *
 * The project session and its worker pool belong to the editor and are reached through StandaloneUiControl; a job holds
 * the editor's project-operation flag from its start to its end, so that the editor's own file commands and every
 * other write answer BUSY(project_operation) meanwhile. Without an editor, the save and open methods answer
 * UNSUPPORTED(no_editor_window).
 */
void registerProjectOps(ControlMethodTable& table);

} // namespace OpenTune
