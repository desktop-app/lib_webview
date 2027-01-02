// This file is part of Desktop App Toolkit,
// a set of libraries for developing nice desktop applications.
//
// For license and copyright information please follow this link:
// https://github.com/desktop-app/legal/blob/master/LEGAL
//
#pragma once

#include "ui/platform/ui_platform_utility.h"
#include "webview/webview_common.h"

#include <memory>
#include <string>
#include <optional>
#include <functional>

#include <rpl/never.h>
#include <rpl/producer.h>

#include <QtCore/QMargins>
#include <QtCore/QRect>
#include <QtCore/QSize>
#include <QtCore/QUrl>
#include <QtGui/QColor>

// Inspired by https://github.com/webview/webview.

class QWidget;

namespace Webview {

class DataStream;

struct NavigationHistoryState {
	std::string url;
	std::string title;
	bool canGoBack : 1 = false;
	bool canGoForward : 1 = false;

	friend inline constexpr bool operator==(
		NavigationHistoryState,
		NavigationHistoryState) = default;
};

struct PopupAnchor {
	std::optional<QSize> outerSize;
	Ui::Platform::ForeignParent transientParent;
};

class ZoomController {
public:
	ZoomController() = default;

	[[nodiscard]] virtual rpl::producer<int> zoomValue() {
		return rpl::never<int>();
	}
	virtual void setZoom(int) {
	}
};

class Interface {
public:
	virtual ~Interface() = default;

	virtual void navigate(std::string url) = 0;
	virtual void navigateToData(std::string id) = 0;

	// Loads the given content without any network requests, giving the
	// document the security origin of baseUrl. Backends that can't provide
	// such origin for local content fall back to navigating to baseUrl.
	virtual void loadHtml(std::string html, std::string baseUrl) {
		navigate(std::move(baseUrl));
	}

	virtual void reload() = 0;

	virtual void init(std::string js) = 0;

	// Same as init(), but the script also runs in every child frame,
	// so that a fresh realm (about:blank iframe) can't be used to
	// sidestep the restrictions the script applies to the top frame.
	virtual void initAllFrames(std::string js) = 0;

	virtual void eval(std::string js) = 0;

	virtual void focus() = 0;

	virtual void setInteractionHandler(Fn<void()> handler) {
	}

	virtual void setOpaqueBg(QColor opaqueBg) = 0;
	virtual void setFullscreen(bool fullscreen) {
	}
	virtual void setInputBlocked(bool blocked) {
	}
	virtual void setVisible(bool visible) {
	}

	[[nodiscard]] virtual QWidget *widget() = 0;
	[[nodiscard]] virtual PopupAnchor popupAnchor() {
		return {};
	}

	virtual void refreshNavigationHistoryState() = 0;
	[[nodiscard]] virtual auto navigationHistoryState()
		-> rpl::producer<NavigationHistoryState> = 0;

	[[nodiscard]] virtual ZoomController *zoomController() {
		return nullptr;
	}

};
enum class DialogType {
	Alert,
	Confirm,
	Prompt,
};

struct DialogArgs {
	QWidget *parent = nullptr;
	Ui::Platform::ForeignParent transientParent;
	DialogType type = DialogType::Alert;
	std::string value;
	std::string text;
	std::string url;
};

struct DialogResult {
	std::string text;
	bool accepted = false;
};
using AsyncDialogHandler = std::function<
	bool(DialogArgs, std::function<void(DialogResult)>)>;

enum class PermissionType {
	Microphone,
	Camera,
	CameraAndMicrophone,
	Geolocation,
};
using PermissionHandler = std::function<
	void(PermissionType, std::function<void(bool)>)>;

struct DataResponse {
	std::unique_ptr<DataStream> stream;
	std::int64_t streamOffset = 0;
	std::int64_t totalSize = 0;
};

struct DataRequest {
	std::string id;
	std::int64_t offset = 0;
	std::int64_t limit = 0; // < 0 means "Range: bytes=offset-" header.
	std::function<void(DataResponse)> done;
};

enum class DataResult {
	Done,
	Pending,
	Failed,
};

struct Message {
	std::string text;
	std::string sourceUrl;
};

enum class ProxyType {
	SOCKS5,
	Unsupported
};

struct ProxySettings {
	ProxyType type;
	std::string host;
	std::string port;
	std::string username;
	std::string password;

	friend inline bool operator==(
		const ProxySettings &,
		const ProxySettings &) = default;
};

// QUrl percent-encodes userinfo and brackets IPv6 hosts for us.
[[nodiscard]] inline std::optional<std::string> ProxyUri(
		const ProxySettings &proxy) {
	auto url = QUrl();
	url.setScheme(QString("socks5"));
	url.setHost(QString::fromStdString(proxy.host));
	url.setPort(QString::fromStdString(proxy.port).toInt());
	if (!proxy.username.empty()) {
		url.setUserName(QString::fromStdString(proxy.username));
		url.setPassword(QString::fromStdString(proxy.password));
	}
	if (!url.isValid() || url.host().isEmpty() || url.port() <= 0) {
		return std::nullopt;
	}
	return url.toEncoded().toStdString();
}

struct Config {
	QWidget *parent = nullptr;
	QColor opaqueBg;
	std::function<void(Message)> messageHandler;
	std::function<bool(std::string,bool)> navigationPolicyHandler;
	std::function<void()> navigationStartHandler;
	std::function<void(bool)> navigationDoneHandler;
	std::function<void()> externalWindowCloseHandler;
	std::function<void(bool)> fullscreenChangedHandler;
	std::function<DialogResult(DialogArgs)> dialogHandler;
	AsyncDialogHandler asyncDialogHandler;
	PermissionHandler permissionHandler;
	std::function<DataResult(DataRequest)> dataRequestHandler;
	std::function<void()> refusedVulnerableHandler;
	std::string dataProtocolOverride;
	std::string dataRequestRedirectHost;
	std::string userDataPath;
	std::string userDataToken;
	bool debug = false;
	bool safe = false;
	bool allowThirdPartyCookies = false;
	WindowMode mode = WindowMode::Embedded;
	WindowStyle windowStyle = WindowStyle::Default;
	QMargins windowMargins;
	QSize initialSize;
	std::string shellMessageToken;
	std::string restrictedOrigin;
	std::string restrictedContentSecurityPolicy;
	std::optional<ProxySettings> proxySettings;
};

struct Available {
	enum class Error {
		None,
		NoWebview2,
		NoWebKitGTK,
		OldWindows,
	};
	Error error = Error::None;
	bool customSchemeRequests = false;
	bool customRangeRequests = false;
	bool customReferer = false;
	std::string details;
};

void ParseRangeHeaderFor(DataRequest &request, std::string_view header);

[[nodiscard]] Available Availability();
[[nodiscard]] inline bool Supported() {
	return Availability().error == Available::Error::None;
}
[[nodiscard]] bool HiddenSupported();
[[nodiscard]] bool KnownVulnerable();
[[nodiscard]] bool SupportsEmbedAfterCreate();
[[nodiscard]] bool SeparateStorageIdSupported();

// HWND on Windows, nullptr on macOS, GtkWindow on Linux.
[[nodiscard]] std::unique_ptr<Interface> CreateInstance(Config config);

[[nodiscard]] std::string GenerateStorageToken();
void ClearStorageDataByToken(const std::string &token);
[[nodiscard]] bool DeferTemporaryStorageRemoval(const QString &path);
void ClearStaleTemporaryStorage();

} // namespace Webview
