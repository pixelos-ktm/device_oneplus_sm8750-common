/*
 * SPDX-FileCopyrightText: Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#define LOG_TAG "android.hardware.health-service.oplus"

#include <array>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <string_view>
#include <unistd.h>

#include <android-base/logging.h>
#include <android/binder_interface_utils.h>
#include <cutils/klog.h>
#include <cutils/properties.h>
#include <health-impl/Health.h>
#include <health/utils.h>

#ifndef CHARGER_FORCE_NO_UI
#define CHARGER_FORCE_NO_UI 0
#endif

#if !CHARGER_FORCE_NO_UI
#include <health-impl/ChargerUtils.h>
#endif

using aidl::android::hardware::health::HalHealthLoop;
using aidl::android::hardware::health::Health;
using aidl::android::hardware::health::HealthInfo;

#if !CHARGER_FORCE_NO_UI
using aidl::android::hardware::health::charger::ChargerCallback;
using aidl::android::hardware::health::charger::ChargerModeMain;

namespace aidl::android::hardware::health {
class ChargerCallbackImpl : public ChargerCallback {
  public:
    explicit ChargerCallbackImpl(const std::shared_ptr<Health>& service)
        : ChargerCallback(service) {}
    bool ChargerEnableSuspend() override { return true; }
};
}  // namespace aidl::android::hardware::health
#endif

namespace {

constexpr const char* kInstanceName = "default";
constexpr std::string_view kChargerArg{"--charger"};
constexpr const char* kStandardBatterySohPath = "/sys/class/power_supply/battery/state_of_health";
constexpr const char* kOplusBatterySohPath = "/sys/class/oplus_chg/battery/battery_soh";
constexpr int kRetryCount = 100;

constexpr std::array<const char*, 3> kUcsiPsyNames = {
        "ucsi-source-psy-soc:qcom,pmic_glink:qcom,ucsi1",
        "ucsi-source-psy-soc:qcom,pmic_glink:qcom,ucsi2",
        "ucsi-source-psy-soc:pmic-glink:ucsi-glink1",
};

class OplusHealth : public Health {
  public:
    using Health::Health;

  protected:
    void UpdateHealthInfo(HealthInfo* health_info) override {
        if (health_info == nullptr || !health_info->batteryHealthData.has_value()) {
            return;
        }

        // OPLUS silicon-carbon fuel gauges deduct deep-discharge protection margin
        // from power_supply/battery/charge_full (e.g. ddrc_curve_v2), causing
        // charge_full / charge_full_design to severely under-report battery health
        // while keeping battery_soh accurate. Derive reported batteryFullChargeUah
        // from real SOH and design capacity without altering kernel FCC or SOC math.
        const int64_t soh = health_info->batteryHealthData->batteryStateOfHealth;
        const int64_t design_uah = health_info->batteryFullChargeDesignCapacityUah;
        if (soh >= 1 && soh <= 100 && design_uah > 0) {
            const int64_t adjusted_uah = (design_uah * soh + 50) / 100;
            if (adjusted_uah > 0 && adjusted_uah <= std::numeric_limits<int32_t>::max()) {
                health_info->batteryFullChargeUah = static_cast<int32_t>(adjusted_uah);
            }
        }
    }
};

void oplus_healthd_board_init(struct healthd_config* hc) {
    for (const char* psy_name : kUcsiPsyNames) {
        hc->ignorePowerSupplyNames.push_back(android::String8(psy_name));
    }

    if (hc->batteryStateOfHealthPath.empty() && access(kStandardBatterySohPath, R_OK) != 0) {
        hc->batteryStateOfHealthPath = android::String8(kOplusBatterySohPath);
    }

    if (property_get_bool("persist.vendor.hal_health.no_batt_psy", false)) {
        KLOG_INFO(LOG_TAG, "no support for batt_psy\n");
        return;
    }

    int retries = kRetryCount;
    int fd = -1;
    unsigned char buf = 0;

    while (retries > 0) {
        fd = open("/sys/class/power_supply/battery/capacity", O_RDONLY);
        if (fd >= 0) {
            KLOG_INFO(LOG_TAG, "opened battery/capacity after %d retries\n", kRetryCount - retries);
            while (retries > 0) {
                const ssize_t ret = read(fd, &buf, 1);
                if (ret >= 0) {
                    KLOG_INFO(LOG_TAG, "Read Batt Capacity after %d retries ret : %zd\n",
                              kRetryCount - retries, ret);
                    close(fd);
                    return;
                }
                retries--;
                usleep(100000);
            }
            KLOG_ERROR(LOG_TAG, "Failed to read Battery Capacity\n");
            close(fd);
            return;
        }
        retries--;
        usleep(100000);
    }

    KLOG_ERROR(LOG_TAG, "Cannot open battery/capacity, fd=%d\n", fd);
}

}  // namespace

int main(int argc, char** argv) {
#ifdef __ANDROID_RECOVERY__
    android::base::InitLogging(argv, android::base::KernelLogger);
#endif
    auto config = std::make_unique<healthd_config>();
    ::android::hardware::health::InitHealthdConfig(config.get());
    oplus_healthd_board_init(config.get());
    auto binder = ndk::SharedRefBase::make<OplusHealth>(kInstanceName, std::move(config));

    if (argc >= 2 && argv[1] == kChargerArg) {
#if !CHARGER_FORCE_NO_UI
        KLOG_INFO(LOG_TAG, "Starting charger mode with UI.\n");
        auto charger_callback =
                std::make_shared<aidl::android::hardware::health::ChargerCallbackImpl>(binder);
        return ChargerModeMain(binder, charger_callback);
#endif
        KLOG_INFO(LOG_TAG, "Starting charger mode without UI.\n");
    } else {
        KLOG_INFO(LOG_TAG, "Starting health HAL.\n");
    }

    auto hal_health_loop = std::make_shared<HalHealthLoop>(binder, binder);
    return hal_health_loop->StartLoop();
}
