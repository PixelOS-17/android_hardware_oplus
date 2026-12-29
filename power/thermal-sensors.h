/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <optional>
#include <string>
#include <vector>

namespace oplus::power {

class ThermalSensors {
  public:
    explicit ThermalSensors(std::vector<std::string> types) : types_(std::move(types)) {}

    // Highest temperature of the sensors in millidegrees Celsius.
    std::optional<int> readMax();

  private:
    void findPaths();

    const std::vector<std::string> types_;
    std::vector<std::string> paths_;
};

}  // namespace oplus::power
