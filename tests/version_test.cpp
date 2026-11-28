// version_test.cpp - LR117. version.h's numbers agree with each other: the
// tag is "LR" + MGPU_LR_NUM and the file version is major.minor.LR.0, so the
// log line, the panel and Explorer's Properties always show the same build.
#include "version.h"
#include <cstdio>
#include <string>

int main()
{
    int fail = 0;
    const std::string tag = MGPU_SOURCE_TAG, fv = MGPU_FILEVER_STR, ver = MGPU_VERSION_STR;
    const std::string want_tag = "LR" + std::to_string(MGPU_LR_NUM);
    const std::string want_fv = std::to_string(MGPU_VER_MAJOR) + "." + std::to_string(MGPU_VER_MINOR) + "." +
                                std::to_string(MGPU_LR_NUM) + ".0";
    const std::string want_ver = std::to_string(MGPU_VER_MAJOR) + "." + std::to_string(MGPU_VER_MINOR);
    if (tag != want_tag) { std::printf("FAIL: MGPU_SOURCE_TAG %s, expected %s\n", tag.c_str(), want_tag.c_str()); ++fail; }
    if (fv != want_fv) { std::printf("FAIL: MGPU_FILEVER_STR %s, expected %s\n", fv.c_str(), want_fv.c_str()); ++fail; }
    if (ver != want_ver) { std::printf("FAIL: MGPU_VERSION_STR %s, expected %s\n", ver.c_str(), want_ver.c_str()); ++fail; }
    std::printf("version_test: %s %s (file version %s): %s\n", MGPU_VERSION_STR, MGPU_SOURCE_TAG, MGPU_FILEVER_STR,
                fail ? "MISMATCH" : "consistent");
    return fail ? 1 : 0;
}
