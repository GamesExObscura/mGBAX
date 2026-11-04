/* mGBAX: GitHub update check and version flag.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "MgbaxUpdate.h"

#include "CoreController.h"
#include "GBAApp.h"
#include "Window.h"

#include <QDesktopServices>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QRegularExpression>
#include <QUrl>

#include <array>
#include <cstring>
#include <string>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace QGBA {
namespace MgbaxUpdate {

const char* const Version = "1.0.0";

// Fixed here, not taken from GitHub's reply, so the download button can only
// ever open mGBAX's own release page.
static const char* const ReleasesApi = "https://api.github.com/repos/GamesExObscura/mGBAX/releases/latest";
static const char* const ReleasesPage = "https://github.com/GamesExObscura/mGBAX/releases/latest";

// "v1.2.3" or "1.2.3" as three numbers. Anything missing counts as 0.
static std::array<int, 3> parseVersion(const QString& text) {
	std::array<int, 3> parts{};
	int at = 0;
	if (at < text.size() && (text[at] == QLatin1Char('v') || text[at] == QLatin1Char('V'))) {
		++at;
	}
	for (auto& part : parts) {
		int first = at;
		while (at < text.size() && text[at] >= QLatin1Char('0') && text[at] <= QLatin1Char('9') && at - first < 6) {
			part = part * 10 + (text[at].unicode() - '0');
			++at;
		}
		if (at == first || at >= text.size() || text[at] != QLatin1Char('.')) {
			break;
		}
		++at;
	}
	return parts;
}

bool isVersionFlag(const char* argument) {
	return strcmp(argument, "-v") == 0 || strcmp(argument, "-V") == 0 || strcmp(argument, "--version") == 0;
}

// mGBAX is a windowed program, so normally there is nowhere to print. A caller
// that connects a pipe or a file (which is what a redirected front end is) is
// used first. Failing that, the line goes to the console it was started from.
void printVersion() {
#ifdef Q_OS_WIN
	std::string line = std::string("mGBAX ") + Version + "\r\n";
	DWORD written = 0;
	HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
	if (out != nullptr && out != INVALID_HANDLE_VALUE) {
		DWORD type = GetFileType(out);
		if (type == FILE_TYPE_PIPE || type == FILE_TYPE_DISK) {
			WriteFile(out, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
			return;
		}
	}
	if (AttachConsole(ATTACH_PARENT_PROCESS)) {
		HANDLE console = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
		if (console != INVALID_HANDLE_VALUE) {
			WriteFile(console, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
			CloseHandle(console);
		}
		FreeConsole();
	}
#else
	printf("mGBAX %s\n", Version);
#endif
}

static bool gameIsRunning() {
	GBAApp* app = GBAApp::app();
	if (!app) {
		return false;
	}
	for (Window* window : app->windows()) {
		if (window && window->controller()) {
			return true;
		}
	}
	return false;
}

void check(QWidget* parent, bool asked) {
	static bool running = false;
	if (running) {
		return;
	}
	running = true;

	QPointer<QWidget> owner(parent);
	QNetworkAccessManager* manager = new QNetworkAccessManager;
	QNetworkRequest request{QUrl(QString::fromLatin1(ReleasesApi))};
	request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("mGBAX/%1").arg(QString::fromLatin1(Version)));
	request.setRawHeader("Accept", "application/vnd.github+json");
	request.setTransferTimeout(5000);
	QNetworkReply* reply = manager->get(request);

	QObject::connect(reply, &QNetworkReply::finished, manager, [manager, reply, owner, asked]() {
		running = false;
		QString latest;
		if (reply->error() == QNetworkReply::NoError) {
			// Drafts and pre-releases are never "latest", so they never prompt.
			QString tag = QJsonDocument::fromJson(reply->read(1 << 20)).object().value(QStringLiteral("tag_name")).toString();
			static const QRegularExpression plain(QStringLiteral("^[0-9A-Za-z._-]{1,32}$"));
			if (plain.match(tag).hasMatch()) {
				latest = tag;
			}
		}
		reply->deleteLater();
		manager->deleteLater();

		QString current = QStringLiteral("v") + QString::fromLatin1(Version);
		if (latest.isEmpty()) {
			if (asked) {
				QMessageBox::warning(owner, QStringLiteral("mGBAX"), QObject::tr("mGBAX couldn't reach GitHub to check for a new version. Check your internet connection and try again."));
			}
			return;
		}
		if (parseVersion(latest) <= parseVersion(QString::fromLatin1(Version))) {
			if (asked) {
				QMessageBox::information(owner, QStringLiteral("mGBAX"), QObject::tr("You have the latest version of mGBAX (%1).").arg(current));
			}
			return;
		}
		// The startup check never interrupts a game: one started before the
		// answer came back is left alone, and the next start asks again.
		if (!asked && gameIsRunning()) {
			return;
		}
		QString text = QObject::tr("You have mGBAX %1.\nmGBAX %2 is available.\n\nOpen the download page?").arg(current, latest);
		if (QMessageBox::question(owner, QStringLiteral("mGBAX - New version"), text) == QMessageBox::Yes) {
			QDesktopServices::openUrl(QUrl(QString::fromLatin1(ReleasesPage)));
		}
	});
}

}
}
