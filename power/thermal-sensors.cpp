/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "thermal-sensors.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>

#include <dirent.h>

#include <algorithm>
#include <memory>

using android::base::ParseInt;
using android::base::ReadFileToString;
using android::base::StartsWith;
using android::base::Trim;

namespace oplus::power {

namespace {

constexpr char kThermalClassPath[] = "/sys/class/thermal";

}  // namespace

std::optional<int> ThermalSensors::readMax() {
    if (paths_.empty()) {
        findPaths();
    }

    std::optional<int> maxTemp;
    for (const auto& path : paths_) {
        std::string content;
        int temp;
        if (ReadFileToString(path, &content) && ParseInt(Trim(content), &temp)) {
            maxTemp = std::max(maxTemp.value_or(temp), temp);
        }
    }

    if (!maxTemp) {
        paths_.clear();
    }

    return maxTemp;
}

void ThermalSensors::findPaths() {
    std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(kThermalClassPath), closedir);
    if (!dir) {
        PLOG(ERROR) << "Failed to open " << kThermalClassPath;
        return;
    }

    while (dirent* entry = readdir(dir.get())) {
        if (!StartsWith(entry->d_name, "thermal_zone")) {
            continue;
        }

        const std::string zone = std::string(kThermalClassPath) + "/" + entry->d_name;
        std::string type;
        if (ReadFileToString(zone + "/type", &type) &&
            std::ranges::find(types_, Trim(type)) != types_.end()) {
            paths_.push_back(zone + "/temp");
        }
    }
}

}  // namespace oplus::power
