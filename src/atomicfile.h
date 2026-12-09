#pragma once

#include <QString>

// Helpers for safely replacing files in place via a sibling temporary file,
// fsync, permission preservation, and atomic rename.
namespace AtomicFile {

// If target is a symlink to an existing file, returns its canonical path so
// atomic replacement updates the real file and preserves the symlink.
// Otherwise returns target unchanged (including for new files and dangling
// symlinks).
QString resolveTarget(const QString &target);

// A QTemporaryFile template in target's directory whose name stays within
// NAME_MAX even for long or multibyte filenames.
QString siblingTempPattern(const QString &target);

// Flushes a written file's data to disk. Returns false on real I/O errors.
bool syncFile(const QString &path);

// Best-effort fsync of a directory after renaming a file into place.
void syncDirectory(const QString &path);

// Syncs tempPath, applies resolvedTarget's existing permissions (or 0644 if
// resolvedTarget doesn't exist yet), atomically renames tempPath over
// resolvedTarget, and syncs the directory. Removes tempPath on failure.
bool replace(const QString &tempPath, const QString &resolvedTarget);

}
