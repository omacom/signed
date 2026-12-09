#pragma once

#include <QStringList>
#include <functional>

// Headless commands for scripts and agents: signed signatures, pages, text,
// render, sign, and so on. None of them needs a display.
bool isCliCommand(const QString &word);
QString cliSummary();
int runCli(const QStringList &arguments);

// Why a PKCS#11 library can't be trusted, or "" if only root can change it.
// `resolvedFile` is canonical (symlinks gone). The file and every directory
// from "/" down to it must be owned by root and not writable by group or
// others; a sticky bit doesn't excuse a writable directory, since anyone
// able to write there can still plant or swap entries beside the library.
// `lookup` returns a path's owner and mode bits (false if it can't be read).
using FileLookup = std::function<bool(const QString &path, unsigned *owner, unsigned *mode)>;
QString moduleTrustProblem(const QString &resolvedFile, const FileLookup &lookup);
