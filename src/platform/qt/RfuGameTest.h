/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
namespace QGBA {
class GBAApp;
class ConfigController;
int runRfuGameTest(GBAApp&, ConfigController&, const char* script);
int runRfuLoadingTest(GBAApp&, ConfigController&, const char*, const char*);
int runRfuDeviceTest(GBAApp&, ConfigController&, char**);
}
