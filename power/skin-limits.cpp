/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Limits the CPU speed by shell temperature with powerhint.json hints. Does
 * nothing if there are none.
 *
 * SKIN_<temp>              from <temp> degrees Celsius
 * SKIN_<temp>_PERFORMANCE  instead of it, in performance mode
 *
 * With _BURST added, if there is such a hint, while there is burst credit left.
 *
 * Credit drains with the CPU load and fills up at a fixed rate, so short loads
 * run fast and long ones end up at the SKIN_<temp> limits.
 */

#include "skin-limits.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/properties.h>
#include <android-base/strings.h>
#include <perfmgr/HintManager.h>

#include <math.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "thermal-sensors.h"

using android::base::GetProperty;
using android::base::ParseInt;
using android::base::ReadFileToString;
using android::base::StartsWith;
using android::perfmgr::HintManager;

namespace oplus::power {

namespace {

using Clock = std::chrono::steady_clock;

constexpr char kHintPrefix[] = "SKIN_";
constexpr char kModeProp[] = "vendor.powerhal.skin";
constexpr char kCpufreqPath[] = "/sys/devices/system/cpu/cpufreq/policy";
constexpr auto kIdleInterval = std::chrono::seconds(3);
// While a limit applies, to notice long loads in time.
constexpr auto kLimitInterval = std::chrono::seconds(1);
// For downloads and other work with the screen off. Doesn't wake up the device.
constexpr auto kScreenOffInterval = std::chrono::seconds(10);
constexpr int kHysteresis = 2000;
// The shell temperature follows the battery and others. If the battery warms up
// this much without any change of it, horae is stuck.
constexpr int kStuckBatteryRise = 2000;

// CPU power is estimated as the sum of speed^3 (GHz^3) of the busy cores.
// 700 is about 15 s of two cores at 3.2 GHz, 20 is one core at 2.7 GHz.
constexpr double kCreditMax = 700;
constexpr double kCreditRefill = 20;

struct Step {
    // Shell temperature in millidegrees Celsius at which the step starts.
    int temp;
    std::string hint;
};

std::vector<Step> readSteps() {
    std::vector<Step> steps;
    for (const auto& hint : HintManager::GetInstance()->GetHints()) {
        int temp;
        if (StartsWith(hint, kHintPrefix) &&
            ParseInt(hint.substr(sizeof(kHintPrefix) - 1), &temp, 0, 100)) {
            steps.push_back({temp * 1000, hint});
        }
    }
    std::ranges::sort(steps, {}, &Step::temp);
    return steps;
}

class CpuLoad {
  public:
    // Estimated energy since the last call, in GHz^3 * s. Infinite if it can't be
    // read, so that there are no endless bursts.
    double sample() {
        const auto busy = readBusy();
        double energy = busy.empty() ? INFINITY : 0;

        for (int cpu = 0; busy.contains(cpu);) {
            const std::string policy = kCpufreqPath + std::to_string(cpu);
            std::string content;
            if (!ReadFileToString(policy + "/stats/time_in_state", &content)) {
                return INFINITY;
            }
            const double speed = averageSpeed(policy, content);
            int last = cpu;
            if (ReadFileToString(policy + "/related_cpus", &content)) {
                std::istringstream cpus(content);
                for (int c; cpus >> c;) {
                    last = std::max(last, c);
                    // CPUs that were offline have no last value
                    if (busy.contains(c) && busy_.contains(c)) {
                        energy += speed * std::max(0.0, busy.at(c) - busy_.at(c));
                    }
                }
            }
            cpu = last + 1;
        }

        busy_ = busy;
        return energy;
    }

  private:
    // Busy time of each CPU in seconds.
    static std::map<int, double> readBusy() {
        std::map<int, double> busy;
        std::string content;
        ReadFileToString("/proc/stat", &content);
        std::istringstream lines(content);
        for (std::string line; std::getline(lines, line);) {
            std::istringstream fields(line);
            std::string name;
            long long user, nice, system, idle, iowait, irq, softirq;
            int cpu;
            fields >> name >> user >> nice >> system >> idle >> iowait >> irq >> softirq;
            if (fields && StartsWith(name, "cpu") && ParseInt(name.substr(3), &cpu)) {
                busy[cpu] = static_cast<double>(user + nice + system + irq + softirq) /
                            sysconf(_SC_CLK_TCK);
            }
        }
        return busy;
    }

    // Average speed^3 of a cluster since the last call.
    double averageSpeed(const std::string& policy, const std::string& timeInState) {
        std::istringstream states(timeInState);
        auto& last = states_[policy];
        double total = 0, sum = 0;
        for (long long khz, time; states >> khz >> time;) {
            const double ghz = khz / 1e6;
            const long long delta = time - std::exchange(last[khz], time);
            total += delta;
            sum += delta * ghz * ghz * ghz;
        }
        return total > 0 ? sum / total : 0;
    }

    std::map<int, double> busy_;
    std::map<std::string, std::map<long long, long long>> states_;
};

class SkinLimits {
  public:
    static SkinLimits* getInstance() {
        static SkinLimits* instance = []() -> SkinLimits* {
            auto steps = readSteps();
            return steps.empty() ? nullptr : new SkinLimits(std::move(steps));
        }();
        return instance;
    }

    void setActive(bool active) {
        {
            std::lock_guard lock(mutex_);
            active_ = active;
        }
        cv_.notify_one();
    }

  private:
    explicit SkinLimits(std::vector<Step> steps) : steps_(std::move(steps)) {
        LOG(INFO) << "Loaded " << steps_.size() << " skin temperature steps";
        std::thread(&SkinLimits::run, this).detach();
    }

    void run() {
        load_.sample();
        bool active = true;
        while (true) {
            updateStep();
            updateCredit();
            applyHint();

            std::unique_lock lock(mutex_);
            cv_.wait_for(lock,
                         !active      ? kScreenOffInterval
                         : step_ >= 0 ? kLimitInterval
                                      : kIdleInterval,
                         [&] { return active_ != active; });
            if (active_ && !active) {
                // The battery may have warmed up before horae gets to run again.
                shellTemp_.reset();
            }
            active = active_;
        }
    }

    // Empty if it can't be read or is stuck.
    std::optional<int> readShellTemp() {
        const auto temp = shell_.readMax();
        const auto battery = battery_.readMax();
        if (temp != shellTemp_) {
            shellTemp_ = temp;
            batteryTemp_ = battery;
        }

        const bool stuck =
                battery && batteryTemp_ && *battery - *batteryTemp_ >= kStuckBatteryRise;
        if (stuck != std::exchange(stuck_, stuck)) {
            LOG(WARNING) << "Shell temperature is " << (stuck ? "stuck" : "updating again");
        }
        return stuck ? std::nullopt : temp;
    }

    void updateStep() {
        const int count = steps_.size();
        const auto temp = readShellTemp();
        if (!temp) {
            // Limit as if hot when the temperature isn't known.
            step_ = count - 1;
            return;
        }

        while (step_ + 1 < count && *temp >= steps_[step_ + 1].temp) {
            step_++;
        }
        while (step_ >= 0 && *temp < steps_[step_].temp - kHysteresis) {
            step_--;
        }
    }

    void updateCredit() {
        const auto now = Clock::now();
        const double seconds = std::chrono::duration<double>(now - last_).count();
        last_ = now;

        credit_ = std::clamp(credit_ + kCreditRefill * seconds - load_.sample(), 0.0, kCreditMax);
        if (credit_ <= 0) {
            bursting_ = false;
        } else if (credit_ >= kCreditMax / 2) {
            bursting_ = true;
        }
    }

    void applyHint() {
        std::string hint;
        if (step_ >= 0) {
            hint = steps_[step_].hint;
            if (GetProperty(kModeProp, "") == "PERFORMANCE") {
                hint += "_PERFORMANCE";
            }
            if (bursting_ && HintManager::GetInstance()->IsHintSupported(hint + "_BURST")) {
                hint += "_BURST";
            }
        }
        if (hint == appliedHint_) {
            return;
        }

        if (!hint.empty() && !HintManager::GetInstance()->DoHint(hint)) {
            LOG(ERROR) << "Failed to apply " << hint;
            return;
        }
        if (!appliedHint_.empty()) {
            HintManager::GetInstance()->EndHint(appliedHint_);
        }
        appliedHint_ = hint;
    }

    const std::vector<Step> steps_;
    ThermalSensors shell_{{"shell_back", "shell_frame", "shell_front"}};
    ThermalSensors battery_{{"battery"}};
    CpuLoad load_;

    std::mutex mutex_;
    std::condition_variable cv_;
    // The framework doesn't repeat the screen state when this service restarts.
    bool active_ = true;

    // Last shell temperature, and the battery temperature when it changed.
    std::optional<int> shellTemp_;
    std::optional<int> batteryTemp_;
    bool stuck_ = false;

    int step_ = -1;
    double credit_ = kCreditMax;
    bool bursting_ = true;
    Clock::time_point last_ = Clock::now();
    std::string appliedHint_;
};

}  // namespace

void startSkinLimits() {
    SkinLimits::getInstance();
}

void setSkinLimitsActive(bool active) {
    if (auto instance = SkinLimits::getInstance()) {
        instance->setActive(active);
    }
}

}  // namespace oplus::power
