// version.h - LR117. The ONE place the build's version lives: the add-on's
// code (log line R141, the panel's banner, About), the file's Windows version
// information (mgpu_bridge.rc - Explorer: hover / Properties > Details) and
// the installer packager (installer/make_package.ps1) all read it.
// Each build: bump MGPU_LR_NUM, MGPU_SOURCE_TAG and MGPU_FILEVER_STR together
// (tests/version_test.cpp fails if they disagree).
// Plain #defines only: the resource compiler reads this file too.
#ifndef MGPU_VERSION_H
#define MGPU_VERSION_H

#define MGPU_VER_MAJOR   3
#define MGPU_VER_MINOR   0
#define MGPU_LR_NUM      120
#define MGPU_VERSION_STR "3.0"
#define MGPU_SOURCE_TAG  "LR120"
#define MGPU_FILEVER_STR "3.0.120.0"

#endif
