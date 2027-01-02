/* The phone's light: a directory with its LED-class files (/dev/ds-torch,
 * prepared by /sbin/init). torch_N sets the current, switch_N turns it on. */
#pragma once

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <string>
#include <vector>

#include "log.h"

class Torch {
public:
    explicit Torch(const char *dir) : mDir(dir)
    {
        DIR *d = opendir(dir);
        while (dirent *e = d ? readdir(d) : nullptr) {
            if (!strncmp(e->d_name, "torch_", 6))
                mLights.push_back(e->d_name);
            else if (!strncmp(e->d_name, "switch_", 7))
                mSwitches.push_back(e->d_name);
        }
        if (d)
            closedir(d);
        ALOGI("torch: %zu light(s), %zu switch(es) in %s", mLights.size(), mSwitches.size(), dir);
    }
    bool present() const { return !mLights.empty(); }
    bool set(bool on)
    {
        bool ok = true;
        if (on)
            for (auto &l : mLights)
                ok &= write(l, kCurrent);
        for (auto &s : mSwitches)
            ok &= write(s, on ? 1 : 0);
        if (!on && mSwitches.empty())
            for (auto &l : mLights)
                ok &= write(l, 0);
        return ok;
    }

private:
    static constexpr int kCurrent = 65; /* mA; what a Poco F5 uses for its own torch */
    bool write(const std::string &name, int value)
    {
        std::string path = mDir + "/" + name + "/brightness";
        int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
        char text[16];
        int n = snprintf(text, sizeof(text), "%d\n", value);
        bool ok = fd >= 0 && ::write(fd, text, size_t(n)) == n;
        if (!ok)
            ALOGE("torch: cannot write %s: %s", path.c_str(), strerror(errno));
        if (fd >= 0)
            close(fd);
        return ok;
    }
    std::string mDir;
    std::vector<std::string> mLights, mSwitches;
};
