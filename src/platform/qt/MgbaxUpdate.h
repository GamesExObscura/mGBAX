/* mGBAX: GitHub update check and version flag.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#pragma once

class QWidget;

namespace QGBA {
namespace MgbaxUpdate {

// This build's own version, shown by -v and compared with the newest release.
extern const char* const Version;

// mGBAX.exe -v or --version prints one line and leaves before anything else
// is created, so a front end such as LaunchBox can read the installed version.
bool isVersionFlag(const char* argument);
void printVersion();

// Asks GitHub for the newest mGBAX release. asked is Help > Check for updates
// (always answers); otherwise it is the startup check, which stays quiet
// unless a newer release exists and never interrupts a running game.
void check(QWidget* parent, bool asked);

}
}
