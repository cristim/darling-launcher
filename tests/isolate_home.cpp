// SPDX-License-Identifier: GPL-3.0-or-later
// Linked into every C++ test (see CMakeLists.txt). The data folder and the settings follow HOME and XDG_*, so whatever
// the caller passed in is replaced before main(): Qt reads the settings location once. The one exception is the stage
// supervisor child a test starts, which must keep its parent's. XDG_RUNTIME_DIR stays real; a crash leaves the folder.
#include "../src/stagesupervisor.h"
#include <QFile>
#include <QTemporaryDir>
#include <memory>
#include <unistd.h>

namespace {
struct IsolateHome {
    std::unique_ptr<QTemporaryDir> dir;
    IsolateHome() {
        // The supervisor's own check: an agent's tests inherit the variable, but not the parent.
        if (qEnvironmentVariableIntValue(StageSupervisor::ParentEnv) == ::getppid()) return;
        dir = std::make_unique<QTemporaryDir>();
        if (!dir->isValid()) qFatal("cannot create a home folder for the test");
        qputenv("HOME", QFile::encodeName(dir->path()));
        for (const char *name : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_STATE_HOME"}) qunsetenv(name);
    }
} const isolateHome;
}
