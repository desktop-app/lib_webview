// This file is part of Desktop App Toolkit,
// a set of libraries for developing nice desktop applications.
//
// For license and copyright information please follow this link:
// https://github.com/desktop-app/legal/blob/master/LEGAL
//
#include "webview/platform/mac/webview_mac.h"

#include "webview/webview_data_stream.h"
#include "webview/webview_data_stream_memory.h"
#include "base/algorithm.h"
#include "base/debug_log.h"
#include "base/flat_set.h"
#include "base/integration.h"
#include "base/unique_qptr.h"
#include "base/weak_ptr.h"
#include "base/flat_map.h"

#include <crl/crl_on_main.h>
#include <crl/crl_time.h>
#include <rpl/rpl.h>

#include <QtCore/QUrl>
#include <QtGui/QDesktopServices>
#include <QtGui/QWindow>
#include <QtWidgets/QApplication>
#include <QtWidgets/QWidget>

#import <Foundation/Foundation.h>
#import <CFNetwork/CFNetwork.h>
#import <WebKit/WebKit.h>
#import <Network/Network.h>

// Private WebKit API. Everything using it is guarded by respondsToSelector,
// _WKFeature / _WKInternalDebugFeature are matched by their string key.
@protocol WebviewWKFeature <NSObject>
@property (nonatomic, readonly, copy) NSString *key;
@end // @protocol WebviewWKFeature

@interface WKPreferences (WebviewPrivate)
+ (NSArray<id<WebviewWKFeature>> *)_features;
+ (NSArray<id<WebviewWKFeature>> *)_internalDebugFeatures;
- (void)_setEnabled:(BOOL)value forFeature:(id<WebviewWKFeature>)feature;
- (void)_setEnabled:(BOOL)value
	forInternalDebugFeature:(id<WebviewWKFeature>)feature;
@end // @interface WKPreferences (WebviewPrivate)

namespace {

constexpr auto kDataUrlScheme = std::string_view("desktopappresource");
constexpr auto kFullDomain = std::string_view("desktopappresource://domain/");
constexpr auto kPartsCacheLimit = 32 * 1024 * 1024;
constexpr auto kUuidSize = 16;

using TaskPointer = id<WKURLSchemeTask>;
using PermissionRequested = std::function<void(
	Webview::PermissionType,
	std::string,
	std::function<void(bool)>)>;

[[nodiscard]] NSString *stdToNS(std::string_view value) {
	return [[NSString alloc]
		initWithBytes:value.data()
		length:value.length()
		encoding:NSUTF8StringEncoding];
}

[[nodiscard]] NSString *RestrictedContentRules(const std::string &origin) {
	const auto string = [NSString stringWithUTF8String:origin.c_str()];
	const auto url = [NSURL URLWithString:string];
	if (!url
		|| ![url.scheme isEqualToString:@"https"]
		|| !url.host.length) {
		return nil;
	}
	const auto httpsOrigin = [NSRegularExpression
		escapedPatternForString:string];
	const auto wssOrigin = [NSRegularExpression escapedPatternForString:
		[@"wss://" stringByAppendingString:[string substringFromIndex:8]]];
	const auto https = [NSString stringWithFormat:@"^%@/", httpsOrigin];
	const auto httpsPort = [NSString stringWithFormat:@"^%@:443/", httpsOrigin];
	const auto wss = [NSString stringWithFormat:@"^%@/", wssOrigin];
	const auto wssPort = [NSString stringWithFormat:@"^%@:443/", wssOrigin];
	const auto rules = @[
		@{
			@"trigger": @{ @"url-filter": @"^https?://" },
			@"action": @{ @"type": @"block" },
		},
		@{
			@"trigger": @{ @"url-filter": @"^wss?://" },
			@"action": @{ @"type": @"block" },
		},
		@{
			@"trigger": @{ @"url-filter": https },
			@"action": @{ @"type": @"ignore-previous-rules" },
		},
		@{
			@"trigger": @{ @"url-filter": httpsPort },
			@"action": @{ @"type": @"ignore-previous-rules" },
		},
		@{
			@"trigger": @{ @"url-filter": wss },
			@"action": @{ @"type": @"ignore-previous-rules" },
		},
		@{
			@"trigger": @{ @"url-filter": wssPort },
			@"action": @{ @"type": @"ignore-previous-rules" },
		},
	];
	const auto data = [NSJSONSerialization
		dataWithJSONObject:rules
		options:0
		error:nil];
	return data
		? [[[NSString alloc]
			initWithData:data
			encoding:NSUTF8StringEncoding] autorelease]
		: nil;
}

[[nodiscard]] std::unique_ptr<char[]> WrapBytes(const char *data, int64 length) {
	Expects(length > 0);

	auto result = std::unique_ptr<char[]>(new char[length]);
	memcpy(result.get(), data, length);
	return result;
}

[[nodiscard]] id<WebviewWKFeature> FindFeature(
		NSArray<id<WebviewWKFeature>> *features,
		NSString *key) {
	for (id<WebviewWKFeature> feature in features) {
		if ([feature respondsToSelector:@selector(key)]
			&& [[feature key] isEqualToString:key]) {
			return feature;
		}
	}
	return nil;
}

// The private WKPreferences keys reach -[WKPreferences _setPeerConnectionEnabled:],
// _setMediaDevicesEnabled: (WKPreferencesPrivate, macOS 10.13.4+) and
// _setAllowsPictureInPictureMediaPlayback: through KVC's _set<Key>: lookup,
// exactly like developerExtrasEnabled above; the JS lock script stays as the
// fallback for the media keys if a future OS drops them. Picture-in-picture is
// the one media presentation a windowless WKWebView could still surface on
// screen, since element fullscreen stays off by default. Lockdown mode
// (public API, macOS 13+) additionally disables JIT, WebAssembly, WebGL and
// a long list of legacy engine features for the whole page.
void DisableRestrictedEngineFeatures(WKWebViewConfiguration *configuration) {
	for (NSString *key in @[
			@"peerConnectionEnabled",
			@"mediaDevicesEnabled",
			@"allowsPictureInPictureMediaPlayback"]) {
		@try {
			[configuration.preferences setValue:@NO forKey:key];
		} @catch (NSException *exception) {
		}
	}
	if (@available(macOS 13, *)) {
		configuration.defaultWebpagePreferences.lockdownModeEnabled = YES;
	}
}

void DisableClipboardReading(WKPreferences *preferences) {
	// navigator.clipboard.read/readText() and document.execCommand("paste")
	// all end up in WebKit's "DOM paste access request", which on macOS pops
	// up a system "Paste" menu right under the cursor. A page can bait a
	// click into that menu, so we turn the request flow off completely. The
	// embedder is expected to expose its own method for reading the
	// clipboard, gated on a real user interaction.
	//
	// Pasting initiated by the user (Cmd+V, the context menu) is allowed
	// before this flag is checked in WebCore, so it keeps working, and so
	// does writing to the clipboard.
	NSString *key = @"DOMPasteAccessRequestsEnabled";
	if ([WKPreferences respondsToSelector:@selector(_internalDebugFeatures)]
		&& [preferences respondsToSelector:
			@selector(_setEnabled:forInternalDebugFeature:)]) {
		if (const auto feature = FindFeature(
				[WKPreferences _internalDebugFeatures],
				key)) {
			[preferences _setEnabled:NO forInternalDebugFeature:feature];
			return;
		}
	}
	if ([WKPreferences respondsToSelector:@selector(_features)]
		&& [preferences respondsToSelector:@selector(_setEnabled:forFeature:)]) {
		if (const auto feature = FindFeature([WKPreferences _features], key)) {
			[preferences _setEnabled:NO forFeature:feature];
		}
	}
}

[[nodiscard]] bool IsAllowedRedirectUrl(
		const QUrl &url,
		const std::string &host) {
	const auto port = url.port(-1);
	return !host.empty()
		&& url.isValid()
		&& !url.isRelative()
		&& !url.scheme().compare(u"https"_q, Qt::CaseInsensitive)
		&& !url.host().compare(
			QString::fromStdString(host),
			Qt::CaseInsensitive)
		&& url.userInfo().isEmpty()
		&& (port == -1 || port == 443);
}

// WHY: WebKit throws when a media decision handler is released uncalled,
// and the popup drops its answer when the panel dies first, so the last
// copy of an unanswered decision denies.
class PermissionDecision final {
public:
	explicit PermissionDecision(std::function<void(bool)> callback);
	~PermissionDecision();

	void resolve(bool allowed);

private:
	std::function<void(bool)> _callback;

};

PermissionDecision::PermissionDecision(std::function<void(bool)> callback)
: _callback(std::move(callback)) {
}

PermissionDecision::~PermissionDecision() {
	resolve(false);
}

void PermissionDecision::resolve(bool allowed) {
	if (const auto callback = base::take(_callback)) {
		callback(allowed);
	}
}

[[nodiscard]] std::function<void(bool)> AnswerOnce(
		std::function<void(bool)> callback) {
	const auto decision = std::make_shared<PermissionDecision>(
		std::move(callback));
	return [=](bool allowed) {
		decision->resolve(allowed);
	};
}

[[nodiscard]] std::string OriginKey(
		WKSecurityOrigin *page,
		WKSecurityOrigin *requester) {
	const auto serialize = [](WKSecurityOrigin *origin) {
		return (origin.protocol.length && origin.host.length)
			? (std::string(origin.protocol.UTF8String)
				+ "://"
				+ origin.host.UTF8String
				+ ':'
				+ std::to_string(origin.port))
			: std::string();
	};
	const auto first = serialize(page);
	const auto second = serialize(requester);
	return (first.empty() || second.empty())
		? std::string()
		: (first + ' ' + second);
}

} // namespace

@interface RedirectDelegate : NSObject<NSURLSessionTaskDelegate> {
}

- (id) initWithHost:(std::string)host;
- (void) URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task willPerformHTTPRedirection:(NSHTTPURLResponse *)response newRequest:(NSURLRequest *)request completionHandler:(void (^)(NSURLRequest * _Nullable))completionHandler;

@end // @interface RedirectDelegate

@implementation RedirectDelegate {
	std::string _host;
}

- (id) initWithHost:(std::string)host {
	if (self = [super init]) {
		_host = std::move(host);
	}
	return self;
}

- (void) URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task willPerformHTTPRedirection:(NSHTTPURLResponse *)response newRequest:(NSURLRequest *)request completionHandler:(void (^)(NSURLRequest * _Nullable))completionHandler {
	NSString *string = request.URL.absoluteString;
	const auto url = QUrl(
		QString::fromUtf8([string UTF8String]),
		QUrl::StrictMode);
	completionHandler(IsAllowedRedirectUrl(url, _host) ? request : nil);
}

@end // @implementation RedirectDelegate

@interface ProxyState : NSObject {
@public
	std::optional<Webview::ProxySettings> settings;
}
@end // @interface ProxyState

@implementation ProxyState
@end // @implementation ProxyState

@interface Handler : NSObject<WKScriptMessageHandler, WKNavigationDelegate, WKUIDelegate, WKURLSchemeHandler> {
}

- (id) initWithMessageHandler:(std::function<void(Webview::Message)>)messageHandler navigationPolicyHandler:(std::function<bool(std::string,bool)>)navigationPolicyHandler navigationStartHandler:(std::function<void()>)navigationStartHandler navigationDoneHandler:(std::function<void(bool)>)navigationDoneHandler dialogHandler:(std::function<Webview::DialogResult(Webview::DialogArgs)>)dialogHandler dataRequested:(std::function<void(id<WKURLSchemeTask>,bool)>)dataRequested permissionRequested:(PermissionRequested)permissionRequested updateStates:(std::function<void()>)updateStates dataDomain:(std::string)dataDomain dataRequestRedirectHost:(std::string)dataRequestRedirectHost proxySettings:(std::optional<Webview::ProxySettings>)proxySettings restricted:(BOOL)restricted;
- (void) userContentController:(WKUserContentController *)userContentController didReceiveScriptMessage:(WKScriptMessage *)message;
- (void) webView:(WKWebView *)webView decidePolicyForNavigationAction:(WKNavigationAction *)navigationAction decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler;
- (void) observeValueForKeyPath:(NSString *)keyPath ofObject:(id)object change:(NSDictionary<NSKeyValueChangeKey,id> *)change context:(void *)context;
- (void) webView:(WKWebView *)webView didStartProvisionalNavigation:(WKNavigation *)navigation;
- (void) webView:(WKWebView *)webView didFinishNavigation:(WKNavigation *)navigation;
- (void) webView:(WKWebView *)webView didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error;
- (void) navigationDone:(BOOL)success;
- (nullable WKWebView *)webView:(WKWebView *)webView createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration forNavigationAction:(WKNavigationAction *)navigationAction windowFeatures:(WKWindowFeatures *)windowFeatures;
- (void) webView:(WKWebView *)webView runOpenPanelWithParameters:(WKOpenPanelParameters *)parameters initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(NSArray<NSURL *> * _Nullable URLs))completionHandler;
- (void) webView:(WKWebView *)webView runJavaScriptAlertPanelWithMessage:(NSString *)message initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(void))completionHandler;
- (void) webView:(WKWebView *)webView runJavaScriptConfirmPanelWithMessage:(NSString *)message initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(BOOL result))completionHandler;
- (void) webView:(WKWebView *)webView runJavaScriptTextInputPanelWithPrompt:(NSString *)prompt defaultText:(NSString *)defaultText initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(NSString *result))completionHandler;
- (void) webView:(WKWebView *)webView requestMediaCapturePermissionForOrigin:(WKSecurityOrigin *)origin initiatedByFrame:(WKFrameInfo *)frame type:(WKMediaCaptureType)type decisionHandler:(void (^)(WKPermissionDecision decision))decisionHandler API_AVAILABLE(macos(12.0));
- (void) webView:(WKWebView *)webView startURLSchemeTask:(id <WKURLSchemeTask>)task;
- (void) webView:(WKWebView *)webView stopURLSchemeTask:(id <WKURLSchemeTask>)task;
- (void) dealloc;

@end // @interface Handler

@interface RestrictedHandler : Handler {
}

- (void) webView:(WKWebView *)webView didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error;
- (void) webView:(WKWebView *)webView decidePolicyForNavigationResponse:(WKNavigationResponse *)navigationResponse decisionHandler:(void (^)(WKNavigationResponsePolicy))decisionHandler;
- (void) webViewWebContentProcessDidTerminate:(WKWebView *)webView;
- (void) webView:(WKWebView *)webView requestMediaCapturePermissionForOrigin:(WKSecurityOrigin *)origin initiatedByFrame:(WKFrameInfo *)frame type:(WKMediaCaptureType)type decisionHandler:(void (^)(WKPermissionDecision decision))decisionHandler API_AVAILABLE(macos(12.0));
- (void) webView:(WKWebView *)webView requestDeviceOrientationAndMotionPermissionForOrigin:(WKSecurityOrigin *)origin initiatedByFrame:(WKFrameInfo *)frame decisionHandler:(void (^)(WKPermissionDecision decision))decisionHandler API_AVAILABLE(macos(12.0));
- (void) webView:(WKWebView *)webView didReceiveAuthenticationChallenge:(NSURLAuthenticationChallenge *)challenge completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition disposition, NSURLCredential *credential))completionHandler;

@end // @interface RestrictedHandler

@implementation Handler {
	std::function<void(Webview::Message)> _messageHandler;
	std::function<bool(std::string,bool)> _navigationPolicyHandler;
	std::function<void()> _navigationStartHandler;
	std::function<void(bool)> _navigationDoneHandler;
	std::function<Webview::DialogResult(Webview::DialogArgs)> _dialogHandler;
	std::function<void(id<WKURLSchemeTask> task, bool started)> _dataRequested;
	PermissionRequested _permissionRequested;
	std::function<void()> _updateStates;
	std::string _dataDomain;
	std::string _dataRequestRedirectHost;
	RedirectDelegate *_redirectDelegate;
	NSURLSession *_redirectSession;
	base::flat_map<TaskPointer, NSURLSessionDataTask*> _redirectedTasks;
	base::has_weak_ptr _guard;
	BOOL _restricted;
}

- (id) initWithMessageHandler:(std::function<void(Webview::Message)>)messageHandler navigationPolicyHandler:(std::function<bool(std::string,bool)>)navigationPolicyHandler navigationStartHandler:(std::function<void()>)navigationStartHandler navigationDoneHandler:(std::function<void(bool)>)navigationDoneHandler dialogHandler:(std::function<Webview::DialogResult(Webview::DialogArgs)>)dialogHandler dataRequested:(std::function<void(id<WKURLSchemeTask>,bool)>)dataRequested permissionRequested:(PermissionRequested)permissionRequested updateStates:(std::function<void()>)updateStates dataDomain:(std::string)dataDomain dataRequestRedirectHost:(std::string)dataRequestRedirectHost proxySettings:(std::optional<Webview::ProxySettings>)proxySettings restricted:(BOOL)restricted {
	if (self = [super init]) {
		_messageHandler = std::move(messageHandler);
		_navigationPolicyHandler = std::move(navigationPolicyHandler);
		_navigationStartHandler = std::move(navigationStartHandler);
		_navigationDoneHandler = std::move(navigationDoneHandler);
		_dialogHandler = std::move(dialogHandler);
		_dataRequested = std::move(dataRequested);
		_permissionRequested = std::move(permissionRequested);
		_updateStates = std::move(updateStates);
		_dataDomain = std::move(dataDomain);
		_dataRequestRedirectHost = std::move(dataRequestRedirectHost);
		_restricted = restricted;
		if (!_dataRequestRedirectHost.empty()) {
			_redirectDelegate = [[RedirectDelegate alloc]
				initWithHost:_dataRequestRedirectHost];
			const auto sessionConfiguration =
				NSURLSessionConfiguration.ephemeralSessionConfiguration;
			if (proxySettings) {
				const auto &proxy = *proxySettings;
				NSString *host = stdToNS(proxy.host);
				const auto settings = [@{
					(__bridge NSString *)kCFNetworkProxiesSOCKSEnable: @YES,
					(__bridge NSString *)kCFNetworkProxiesSOCKSProxy: host,
					(__bridge NSString *)kCFNetworkProxiesSOCKSPort:
						[NSNumber numberWithInt:QString::fromStdString(proxy.port).toInt()],
				} mutableCopy];
				[host release];
				if (!proxy.username.empty()) {
					NSString *username = stdToNS(proxy.username);
					NSString *password = stdToNS(proxy.password);
					settings[(__bridge NSString *)kCFNetworkProxiesSOCKSUser] = username;
					settings[(__bridge NSString *)kCFNetworkProxiesSOCKSPassword] = password;
					[username release];
					[password release];
				}
				sessionConfiguration.connectionProxyDictionary = settings;
				[settings release];
			}
			_redirectSession = [[NSURLSession
				sessionWithConfiguration:sessionConfiguration
				delegate:_redirectDelegate
				delegateQueue:nil] retain];
		}
	}
	return self;
}

- (void) userContentController:(WKUserContentController *)userContentController
	   didReceiveScriptMessage:(WKScriptMessage *)message {
	if (!message.frameInfo.isMainFrame) {
		return;
	}
	id body = [message body];
	if ([body isKindOfClass:[NSString class]]) {
		NSString *string = (NSString*)body;
		NSString *sourceUrl = message.frameInfo.request.URL.absoluteString;
		_messageHandler(Webview::Message{
			.text = [string UTF8String],
			.sourceUrl = sourceUrl ? [sourceUrl UTF8String] : "",
		});
	}
}

- (void) webView:(WKWebView *)webView decidePolicyForNavigationAction:(WKNavigationAction *)navigationAction decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler {
	NSString *string = [[[navigationAction request] URL] absoluteString];
	WKFrameInfo *target = [navigationAction targetFrame];
	const auto newWindow = !target;
	const auto url = [string UTF8String];
	auto download = false;
	if (@available(macOS 11.3, *)) {
		download = navigationAction.shouldPerformDownload;
	}
	if (_restricted
		&& (newWindow
			|| !target.isMainFrame
			|| download)) {
		decisionHandler(WKNavigationActionPolicyCancel);
		return;
	}
	if (newWindow) {
		if (_navigationPolicyHandler && _navigationPolicyHandler(url, true)) {
			QDesktopServices::openUrl(QString::fromUtf8(url));
		}
		decisionHandler(WKNavigationActionPolicyCancel);
	} else {
		if ([target isMainFrame]
			&& !std::string(url).starts_with(_dataDomain)
			&& _navigationPolicyHandler
			&& !_navigationPolicyHandler(url, false)) {
			decisionHandler(WKNavigationActionPolicyCancel);
		} else {
			decisionHandler(WKNavigationActionPolicyAllow);
		}
	}
}

- (void) observeValueForKeyPath:(NSString *)keyPath ofObject:(id)object change:(NSDictionary<NSKeyValueChangeKey,id> *)change context:(void *)context {
	if ([keyPath isEqualToString:@"URL"] || [keyPath isEqualToString:@"title"]) {
		if (_updateStates) {
			_updateStates();
		}
	}
}

- (void) webView:(WKWebView *)webView didStartProvisionalNavigation:(WKNavigation *)navigation {
	if (_navigationStartHandler) {
		_navigationStartHandler();
	}
}

- (void) webView:(WKWebView *)webView didFinishNavigation:(WKNavigation *)navigation {
	[self navigationDone:YES];
}

- (void) webView:(WKWebView *)webView didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error {
	[self navigationDone:NO];
}

- (void) navigationDone:(BOOL)success {
	if (_navigationDoneHandler) {
		_navigationDoneHandler(success);
	}
	if (_updateStates) {
		_updateStates();
	}
}

- (nullable WKWebView *) webView:(WKWebView *)webView createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration forNavigationAction:(WKNavigationAction *)navigationAction windowFeatures:(WKWindowFeatures *)windowFeatures {
	if (_restricted) {
		return nil;
	}
	NSString *string = [[[navigationAction request] URL] absoluteString];
	const auto url = [string UTF8String];
	if (_navigationPolicyHandler && _navigationPolicyHandler(url, true)) {
		QDesktopServices::openUrl(QString::fromUtf8(url));
	}
	return nil;
}

- (void) webView:(WKWebView *)webView runOpenPanelWithParameters:(WKOpenPanelParameters *)parameters initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(NSArray<NSURL *> * _Nullable URLs))completionHandler {
	if (_restricted) {
		completionHandler(nil);
		return;
	}

	NSOpenPanel *openPanel = [NSOpenPanel openPanel];

	if (@available(macOS 10.13.4, *)) {
		[openPanel setCanChooseDirectories:parameters.allowsDirectories];
	}
	[openPanel setCanChooseFiles:YES];
	[openPanel setAllowsMultipleSelection:parameters.allowsMultipleSelection];
	[openPanel setResolvesAliases:YES];

	[openPanel beginWithCompletionHandler:^(NSInteger result){
		if (result == NSModalResponseOK) {
			completionHandler([openPanel URLs]);
		} else {
			completionHandler(nil);
		}
	}];

}

- (void) webView:(WKWebView *)webView runJavaScriptAlertPanelWithMessage:(NSString *)message initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(void))completionHandler {
	if (_restricted) {
		completionHandler();
		return;
	}
	auto text = [message UTF8String];
	auto uri = [[[frame request] URL] absoluteString];
	auto url = [uri UTF8String];
	const auto result = _dialogHandler(Webview::DialogArgs{
		.type = Webview::DialogType::Alert,
		.text = text,
		.url = url,
	});
	completionHandler();
}

- (void) webView:(WKWebView *)webView runJavaScriptConfirmPanelWithMessage:(NSString *)message initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(BOOL result))completionHandler {
	if (_restricted) {
		completionHandler(NO);
		return;
	}
	auto text = [message UTF8String];
	auto uri = [[[frame request] URL] absoluteString];
	auto url = [uri UTF8String];
	const auto result = _dialogHandler(Webview::DialogArgs{
		.type = Webview::DialogType::Confirm,
		.text = text,
		.url = url,
	});
	completionHandler(result.accepted ? YES : NO);
}

- (void) webView:(WKWebView *)webView runJavaScriptTextInputPanelWithPrompt:(NSString *)prompt defaultText:(NSString *)defaultText initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(NSString *result))completionHandler {
	if (_restricted) {
		completionHandler(nil);
		return;
	}
	auto text = [prompt UTF8String];
	auto value = [defaultText UTF8String];
	auto uri = [[[frame request] URL] absoluteString];
	auto url = [uri UTF8String];
	const auto result = _dialogHandler(Webview::DialogArgs{
		.type = Webview::DialogType::Prompt,
		.value = value,
		.text = text,
		.url = url,
	});
	if (result.accepted) {
		completionHandler([NSString stringWithUTF8String:result.text.c_str()]);
	} else {
		completionHandler(nil);
	}
}

- (void) webView:(WKWebView *)webView requestMediaCapturePermissionForOrigin:(WKSecurityOrigin *)origin initiatedByFrame:(WKFrameInfo *)frame type:(WKMediaCaptureType)type decisionHandler:(void (^)(WKPermissionDecision decision))decisionHandler {
	using Type = Webview::PermissionType;
	const auto permission = [&]() -> std::optional<Type> {
		switch (type) {
		case WKMediaCaptureTypeCamera:
			return Type::Camera;
		case WKMediaCaptureTypeMicrophone:
			return Type::Microphone;
		case WKMediaCaptureTypeCameraAndMicrophone:
			return Type::CameraAndMicrophone;
		}
		return std::nullopt;
	}();
	if (!permission || !_permissionRequested) {
		decisionHandler(WKPermissionDecisionDeny);
		return;
	}
	void (^handler)(WKPermissionDecision) = [decisionHandler copy];
	_permissionRequested(
		*permission,
		OriginKey(origin, frame.securityOrigin),
		[handler](bool allowed) {
			handler(allowed
				? WKPermissionDecisionGrant
				: WKPermissionDecisionDeny);
			[handler release];
		});
}

- (void) webView:(WKWebView *)webView startURLSchemeTask:(id<WKURLSchemeTask>)task {
	if (![self processRedirect:task]) {
		_dataRequested(task, true);
	}
}

- (BOOL) processRedirect:(id<WKURLSchemeTask>)task {
	NSString *url = task.request.URL.absoluteString;
	NSString *prefix = stdToNS(_dataDomain);
	if (![url hasPrefix:prefix] || !_redirectSession) {
		[prefix release];
		return NO;
	}
	NSString *resource = [url substringFromIndex:[prefix length]];
	[prefix release];
	const auto id = QByteArray([resource UTF8String]);
	const auto host = QByteArray::fromStdString(_dataRequestRedirectHost);
	const auto slash = id.indexOf('/');
	if (slash <= 0
		|| id.first(slash).compare(host, Qt::CaseInsensitive)) {
		return NO;
	}
	const auto target = QUrl(
		QString::fromUtf8("https://" + id),
		QUrl::StrictMode);
	if (!IsAllowedRedirectUrl(target, _dataRequestRedirectHost)
		|| target.port(-1) != -1) {
		return NO;
	}
	const auto encoded = target.toEncoded();
	NSMutableURLRequest *redirected = [task.request mutableCopy];
	redirected.URL = [NSURL URLWithString:
		[NSString stringWithUTF8String:encoded.constData()]];
	[redirected
		setValue:@"http://desktop-app-resource/page.html"
		forHTTPHeaderField:@"Referer"];

	const auto weak = base::make_weak(&_guard);

	NSURLSessionDataTask *dataTask = [_redirectSession
		dataTaskWithRequest:redirected
		completionHandler:^(
				NSData * _Nullable data,
				NSURLResponse * _Nullable response,
				NSError * _Nullable error) {
			if (response) [response retain];
			if (error) [error retain];
			if (data) [data retain];
			crl::on_main([=] {
				if (weak) {
					const auto i = _redirectedTasks.find(task);
					if (i == end(_redirectedTasks)) {
						return;
					}
					NSURLSessionDataTask *dataTask = i->second;
					_redirectedTasks.erase(i);

					if (error) {
						[task didFailWithError:error];
					} else {
						[task didReceiveResponse:response];
						[task didReceiveData:data];
						[task didFinish];
					}
					[task release];
					[dataTask release];
				}
				if (response) [response release];
				if (error) [error release];
				if (data) [data release];
			});
		}];

	[task retain];
	[dataTask retain];
	_redirectedTasks.emplace(task, dataTask);

	[dataTask resume];
	return YES;
}

- (void) webView:(WKWebView *)webView stopURLSchemeTask:(id <WKURLSchemeTask>)task {
	const auto i = _redirectedTasks.find(task);
	if (i != end(_redirectedTasks)) {
		NSURLSessionDataTask *dataTask = i->second;
		_redirectedTasks.erase(i);

		[task release];
		[dataTask cancel];
		[dataTask release];
	} else {
		_dataRequested(task, false);
	}
}

- (void) dealloc {
	[_redirectSession invalidateAndCancel];
	for (const auto &[task, dataTask] : base::take(_redirectedTasks)) {
		NSError *error = [NSError
			errorWithDomain:@"org.telegram.desktop"
			code:404
			userInfo:nil];
		[task didFailWithError:error];
		[task release];
		[dataTask cancel];
		[dataTask release];
	}
	[_redirectSession release];
	[_redirectDelegate release];
	[super dealloc];
}

@end // @implementation Handler

@implementation RestrictedHandler

- (void) webView:(WKWebView *)webView didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
	// A refused connection, DNS failure or cancelled policy decision never
	// reaches didFailNavigation; the restricted carrier should learn about it
	// right away instead of waiting for its handshake deadline.
	[self navigationDone:NO];
}

- (void) webView:(WKWebView *)webView decidePolicyForNavigationResponse:(WKNavigationResponse *)navigationResponse decisionHandler:(void (^)(WKNavigationResponsePolicy))decisionHandler {
	const auto mime = navigationResponse.response.MIMEType;
	decisionHandler(navigationResponse.forMainFrame
		&& navigationResponse.canShowMIMEType
		&& mime
		&& [mime caseInsensitiveCompare:@"text/html"] == NSOrderedSame
		? WKNavigationResponsePolicyAllow
		: WKNavigationResponsePolicyCancel);
}

// Implementing this selector on the delegate makes WebKit skip its one-shot
// automatic reload after a WebContent process crash, so it must stay on the
// restricted handler only: an ordinary embed keeps WebKit's default recovery,
// while the restricted carrier wants the failure reported immediately.
- (void) webViewWebContentProcessDidTerminate:(WKWebView *)webView {
	[self navigationDone:NO];
}

- (void) webView:(WKWebView *)webView requestMediaCapturePermissionForOrigin:(WKSecurityOrigin *)origin initiatedByFrame:(WKFrameInfo *)frame type:(WKMediaCaptureType)type decisionHandler:(void (^)(WKPermissionDecision decision))decisionHandler {
	decisionHandler(WKPermissionDecisionDeny);
}

- (void) webView:(WKWebView *)webView requestDeviceOrientationAndMotionPermissionForOrigin:(WKSecurityOrigin *)origin initiatedByFrame:(WKFrameInfo *)frame decisionHandler:(void (^)(WKPermissionDecision decision))decisionHandler {
	decisionHandler(WKPermissionDecisionDeny);
}

- (void) webView:(WKWebView *)webView didReceiveAuthenticationChallenge:(NSURLAuthenticationChallenge *)challenge completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition disposition, NSURLCredential *credential))completionHandler {
	const auto method = challenge.protectionSpace.authenticationMethod;
	completionHandler(
		[method isEqualToString:NSURLAuthenticationMethodServerTrust]
			? NSURLSessionAuthChallengePerformDefaultHandling
			: NSURLSessionAuthChallengeCancelAuthenticationChallenge,
		nil);
}

@end // @implementation RestrictedHandler

namespace Webview {
namespace {

[[nodiscard]] NSMapTable<WKWebsiteDataStore*, ProxyState*> *ProxyStates() {
	static const auto states = [[NSMapTable alloc]
		initWithKeyOptions:NSPointerFunctionsWeakMemory
			| NSPointerFunctionsObjectPointerPersonality
		valueOptions:NSPointerFunctionsStrongMemory
		capacity:0];
	return states;
}

[[nodiscard]] bool ApplyProxySettings(
		WKWebsiteDataStore *store,
		const std::optional<ProxySettings> &settings) API_AVAILABLE(macos(14.0)) {
	const auto states = ProxyStates();
	const auto state = [states objectForKey:store];
	if (state && state->settings == settings) {
		return true;
	} else if (!settings && !state) {
		// Do not overwrite proxy configurations installed by other clients.
		return true;
	}
	if (settings) {
		const auto &proxy = *settings;
		const auto endpoint = nw_endpoint_create_host(
			proxy.host.c_str(),
			proxy.port.c_str());
		if (!endpoint) {
			return false;
		}
		const auto proxyConfig = nw_proxy_config_create_socksv5(endpoint);
		nw_release(endpoint);
		if (!proxyConfig) {
			return false;
		}
		if (!proxy.username.empty()) {
			nw_proxy_config_set_username_and_password(
				proxyConfig,
				proxy.username.c_str(),
				proxy.password.c_str());
		}
		store.proxyConfigurations = @[ (id)proxyConfig ];
		nw_release(proxyConfig);
	} else {
		store.proxyConfigurations = @[];
	}
	if (!state) {
		const auto added = [[ProxyState alloc] init];
		[states setObject:added forKey:store];
		[added release];
	}
	[states objectForKey:store]->settings = settings;
	return true;
}

class Instance final : public Interface, public base::has_weak_ptr {
public:
	explicit Instance(Config config);
	~Instance();

	void navigate(std::string url) override;
	void navigateToData(std::string id) override;
	void loadHtml(std::string html, std::string baseUrl) override;
	void reload() override;

	void init(std::string js) override;
	void initAllFrames(std::string js) override;
	void eval(std::string js) override;

	void focus() override;
	void setInteractionHandler(Fn<void()> handler) override;

	QWidget *widget() override;
	[[nodiscard]] bool failed() const {
		return _failed;
	}

	void refreshNavigationHistoryState() override;
	auto navigationHistoryState()
	-> rpl::producer<NavigationHistoryState> override;

	void setOpaqueBg(QColor opaqueBg) override;

private:
	enum class RestrictedRulesState {
		None,
		Pending,
		Ready,
		Failed,
	};

	struct Task {
		int index = 0;
		crl::time started = 0;
	};
	struct PartialResource {
		uint32 index = 0;
		uint32 total = 0;
		std::string mime;
	};
	struct PartData {
		std::unique_ptr<char[]> bytes;
		int64 length = 0;
	};
	struct CachedResult {
		std::string mime;
		NSData *data = nil;
		int64 requestFrom = 0;
		int64 requestLength = 0;
		int64 total = 0;

		explicit operator bool() const {
			return data != nil;
		}
	};
	using CacheKey = uint64;

	static void TaskFail(TaskPointer task);
	void taskFail(TaskPointer task, int indexToCheck);
	void taskDone(
		TaskPointer task,
		int indexToCheck,
		const std::string &mime,
		NSData *data,
		int64 offset,
		int64 total);

	void processDataRequest(TaskPointer task, bool started);
	void requestMediaPermission(
		PermissionType type,
		std::string origin,
		std::function<void(bool)> done);

	[[nodiscard]] CachedResult fillFromCache(const DataRequest &request);
	void addToCache(uint32 resourceIndex, int64 offset, PartData data);
	void removeCacheEntry(CacheKey key);
	void pruneCache();

	void compileRestrictedRules(
		const std::string &origin,
		const std::string &path);
	void finishRestrictedRules(
		WKContentRuleList *rules,
		NSError *error);
	void navigateNow(const std::string &url);
	void updateHistoryStates();

	[[nodiscard]] static CacheKey KeyFromValues(
		uint32 resourceIndex,
		int64 offset);
	[[nodiscard]] static uint32 ResourceIndexFromKey(CacheKey key);
	[[nodiscard]] static int64 OffsetFromKey(CacheKey key);

	WKUserContentController *_manager = nullptr;
	WKWebView *_webview = nullptr;
	Handler *_handler = nullptr;
	base::unique_qptr<QWindow> _window;
	base::unique_qptr<QWidget> _widget;
	std::string _dataProtocol;
	std::string _dataDomain;
	std::function<DataResult(DataRequest)> _dataRequestHandler;
	PermissionHandler _permissionHandler;
	rpl::variable<NavigationHistoryState> _navigationHistoryState;

	base::flat_map<TaskPointer, Task> _tasks;
	base::flat_map<std::string, PartialResource> _partialResources;
	base::flat_map<CacheKey, PartData> _partsCache;
	std::vector<CacheKey> _partsLRU;
	// WebKit asks again after a reload or idle time, Allow lasts per view.
	base::flat_set<std::pair<std::string, PermissionType>> _allowedMedia;
	RestrictedRulesState _restrictedRulesState = RestrictedRulesState::None;
	std::string _pendingNavigation;
	int64 _cacheTotal = 0;
	int _taskAutoincrement = 0;
	id _eventMonitor = nil;
	Fn<void()> _interactionHandler;
	bool _failed = false;

};

[[nodiscard]] NSUUID *UuidFromToken(const std::string &token) {
	const auto bytes = reinterpret_cast<const unsigned char*>(token.data());
	return (token.size() == kUuidSize)
		? [[NSUUID alloc] initWithUUIDBytes:bytes]
		: nil;
}

[[nodiscard]] std::string UuidToToken(NSUUID *uuid) {
	if (!uuid) {
		return std::string();
	}
	auto result = std::string(kUuidSize, ' ');
	const auto bytes = reinterpret_cast<unsigned char*>(result.data());
	[uuid getUUIDBytes:bytes];
	return result;
}

[[nodiscard]] bool ClosePopupsByPress(NSEvent *event, NSView *webview) {
	// Qt never sees a press on the web view of an already key window.
	if (event.type != NSEventTypeLeftMouseDown
		|| (event.modifierFlags & NSEventModifierFlagControl)
		|| ![event.window isKeyWindow]
		|| !QApplication::activePopupWidget()) {
		return false;
	}
	NSView *content = event.window.contentView;
	const auto point = [content.superview
		convertPoint:event.locationInWindow
		fromView:nil];
	NSView *hit = [content hitTest:point];
	if (![hit isDescendantOf:webview]) {
		return false;
	}
	base::Integration::Instance().enterFromEventLoop([] {
		while (const auto widget = QApplication::activePopupWidget()) {
			if (!widget->close()) {
				break;
			}
		}
	});
	return true;
}

Instance::Instance(Config config) {
	const auto weak = base::make_weak(this);
	const auto handleDataRequest = [=](id<WKURLSchemeTask> task, bool started) {
		if (weak) {
			processDataRequest(task, started);
		} else if (started) {
			TaskFail(task);
		}
	};
	const auto handlePermissionRequest = [=](
			PermissionType type,
			std::string origin,
			std::function<void(bool)> done) {
		if (weak) {
			requestMediaPermission(type, std::move(origin), std::move(done));
		} else {
			done(false);
		}
	};

	WKWebViewConfiguration *configuration = [[WKWebViewConfiguration alloc] init];
	const auto restricted = !config.restrictedOrigin.empty();
	const auto debug = config.debug && !restricted;
	_manager = configuration.userContentController;
	_dataProtocol = kDataUrlScheme;
	_dataDomain = kFullDomain;
	if (!config.dataProtocolOverride.empty()) {
		_dataProtocol = config.dataProtocolOverride;
		_dataDomain = _dataProtocol + "://domain/";
	}
	if (debug) {
		[configuration.preferences setValue:@YES forKey:@"developerExtrasEnabled"];
	}
	if (config.safe) {
		[configuration.preferences setValue:@NO forKey:@"fraudulentWebsiteWarningEnabled"];
	}
	if (restricted) {
		_restrictedRulesState = RestrictedRulesState::Pending;
		configuration.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
		configuration.mediaTypesRequiringUserActionForPlayback
			= WKAudiovisualMediaTypeAll;
		configuration.allowsAirPlayForMediaPlayback = NO;
		DisableRestrictedEngineFeatures(configuration);
	}
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
	if (restricted && config.mode == WindowMode::Hidden) {
		if (@available(macOS 14.0, *)) {
			configuration.preferences.inactiveSchedulingPolicy
				= WKInactiveSchedulingPolicyNone;
		}
	}
#endif // __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
	DisableClipboardReading(configuration.preferences);
	const auto updateStates = [=] {
		updateHistoryStates();
	};
	const auto handler = restricted
		? [RestrictedHandler alloc]
		: [Handler alloc];
	_handler = [handler initWithMessageHandler:config.messageHandler navigationPolicyHandler:config.navigationPolicyHandler navigationStartHandler:config.navigationStartHandler navigationDoneHandler:config.navigationDoneHandler dialogHandler:config.dialogHandler dataRequested:handleDataRequest permissionRequested:handlePermissionRequest updateStates:updateStates dataDomain:_dataDomain dataRequestRedirectHost:std::move(config.dataRequestRedirectHost) proxySettings:config.proxySettings restricted:restricted];
	_dataRequestHandler = std::move(config.dataRequestHandler);
	_permissionHandler = std::move(config.permissionHandler);
	[configuration setURLSchemeHandler:_handler forURLScheme:stdToNS(_dataProtocol)];
	if (!restricted) {
		if (@available(macOS 14, *)) {
			if (config.userDataToken != LegacyStorageIdToken().toStdString()) {
				NSUUID *uuid = UuidFromToken(config.userDataToken);
				[configuration setWebsiteDataStore:[WKWebsiteDataStore dataStoreForIdentifier:uuid]];
				[uuid release];
			}
		}
	}
	if (@available(macOS 14, *)) {
		auto store = configuration.websiteDataStore;
		if (!store) {
			store = [WKWebsiteDataStore defaultDataStore];
		}
		if (!ApplyProxySettings(store, config.proxySettings)) {
			_failed = true;
			_manager = nullptr;
			[configuration release];
			return;
		}
	} else if (config.proxySettings) {
		// Older macOS cannot apply proxy settings, fail instead of leaking.
		_failed = true;
		_manager = nullptr;
		[configuration release];
		return;
	}
	_webview = [[WKWebView alloc] initWithFrame:NSZeroRect configuration:configuration];
	if (@available(macOS 13.3, *)) {
		_webview.inspectable = debug ? YES : NO;
	}
	[_manager addScriptMessageHandler:_handler name:@"external"];
	[_webview setNavigationDelegate:_handler];
	[_webview setUIDelegate:_handler];

	[_webview addObserver:_handler forKeyPath:@"URL" options:NSKeyValueObservingOptionNew context:nil];
	[_webview addObserver:_handler forKeyPath:@"title" options:NSKeyValueObservingOptionNew context:nil];

	[configuration release];

	if (config.mode != WindowMode::Hidden) {
		_window.reset(QWindow::fromWinId(WId(_webview)));
		_widget.reset(
			QWidget::createWindowContainer(
				_window.get(),
				config.parent,
				Qt::FramelessWindowHint));
	}

	setOpaqueBg(config.opaqueBg);
	init(R"(
window.external = {
	invoke: function(s) {
		window.webkit.messageHandlers.external.postMessage(s);
	}
};)");
	if (restricted) {
		compileRestrictedRules(
			config.restrictedOrigin,
			config.userDataPath);
	}
}

Instance::~Instance() {
	invalidate_weak_ptrs(this);
	if (_eventMonitor) {
		[NSEvent removeMonitor:_eventMonitor];
		_eventMonitor = nil;
	}
	base::take(_window);
	base::take(_widget);
	[_manager removeScriptMessageHandlerForName:@"external"];
	[_webview setNavigationDelegate:nil];
	[_handler release];
	[_webview release];
}

void Instance::TaskFail(TaskPointer task) {
	[task didFailWithError:[NSError errorWithDomain:@"org.telegram.desktop" code:404 userInfo:nil]];
}

void Instance::taskFail(TaskPointer task, int indexToCheck) {
	if (indexToCheck) {
		const auto i = _tasks.find(task);
		if (i == end(_tasks) || i->second.index != indexToCheck) {
			return;
		}
		_tasks.erase(i);
	}
	TaskFail(task);
}

void Instance::taskDone(
		TaskPointer task,
		int indexToCheck,
		const std::string &mime,
		NSData *data,
		int64 offset,
		int64 total) {
	Expects(data != nil);

	if (indexToCheck) {
		const auto i = _tasks.find(task);
		if (i == end(_tasks) || i->second.index != indexToCheck) {
			return;
		}
		_tasks.erase(i);
	}

	const auto length = int64([data length]);
	const auto partial = (offset > 0) || (total != length);
	NSMutableDictionary *headers = [@{
		@"Content-Type": stdToNS(mime),
		@"Accept-Ranges": @"bytes",
		@"Cache-Control": @"no-store",
		@"Content-Length": stdToNS(std::to_string(length)),
	} mutableCopy];
	if (partial) {
		headers[@"Content-Range"] = stdToNS("bytes "
			+ std::to_string(offset)
			+ '-'
			+ std::to_string(offset + length - 1)
			+ '/'
			+ std::to_string(total));
	}
	NSHTTPURLResponse *response = [[NSHTTPURLResponse alloc]
		initWithURL:task.request.URL
		statusCode:(partial ? 206 : 200)
		HTTPVersion:@"HTTP/1.1"
		headerFields:headers];

	[task didReceiveResponse:response];
	[task didReceiveData:data];
	[task didFinish];
}

Instance::CacheKey Instance::KeyFromValues(uint32 resourceIndex, int64 offset) {
	return (uint64(resourceIndex) << 32) | uint32(offset);
}

uint32 Instance::ResourceIndexFromKey(CacheKey key) {
	return uint32(key >> 32);
}

int64 Instance::OffsetFromKey(CacheKey key) {
	return int64(key & 0xFFFFFFFFULL);
}

void Instance::addToCache(uint32 resourceIndex, int64 offset, PartData data) {
	auto key = KeyFromValues(resourceIndex, offset);
	while (true) { // Remove parts that are already in cache.
		auto i = _partsCache.upper_bound(key);
		if (i != begin(_partsCache)) {
			--i;
			const auto alreadyIndex = ResourceIndexFromKey(i->first);
			if (alreadyIndex == resourceIndex) {
				const auto &already = i->second;
				const auto alreadyOffset = OffsetFromKey(i->first);
				const auto alreadyTill = alreadyOffset + already.length;
				if (alreadyTill >= offset + data.length) {
					return; // Fully in cache.
				} else if (alreadyTill > offset) {
					const auto delta = alreadyTill - offset;
					offset += delta;
					data.length -= delta;
					data.bytes = WrapBytes(data.bytes.get() + delta, data.length);
					key = KeyFromValues(resourceIndex, offset);
					continue;
				}
			}
			++i;
		}
		if (i != end(_partsCache)) {
			const auto alreadyIndex = ResourceIndexFromKey(i->first);
			if (alreadyIndex == resourceIndex) {
				const auto &already = i->second;
				const auto alreadyOffset = OffsetFromKey(i->first);
				Assert(alreadyOffset > offset);
				const auto alreadyTill = alreadyOffset + already.length;
				if (alreadyTill <= offset + data.length) {
					removeCacheEntry(i->first);
					continue;
				} else if (alreadyOffset < offset + data.length) {
					const auto delta = offset + data.length - alreadyOffset;
					data.length -= delta;
					data.bytes = WrapBytes(data.bytes.get(), data.length);
					continue;
				}
			}
		}
		break;
	}
	_partsLRU.push_back(key);
	_cacheTotal += data.length;
	_partsCache[key] = std::move(data);
	pruneCache();
}

void Instance::pruneCache() {
	while (_cacheTotal > kPartsCacheLimit) {
		Assert(!_partsLRU.empty());
		removeCacheEntry(_partsLRU.front());
	}
}

void Instance::updateHistoryStates() {
	NSURL *maybeUrl = [_webview URL];
	NSString *maybeTitle = [_webview title];
	const auto url = maybeUrl
		? std::string([[maybeUrl absoluteString] UTF8String])
		: std::string();
	const auto title = maybeTitle
		? std::string([maybeTitle UTF8String])
		: std::string();
	_navigationHistoryState = NavigationHistoryState{
		.url = url,
		.title = title,
		.canGoBack = ([_webview canGoBack] == YES),
		.canGoForward = ([_webview canGoForward] == YES),
	};
}

void Instance::removeCacheEntry(CacheKey key) {
	auto &part = _partsCache[key];
	Assert(part.length > 0);
	Assert(_cacheTotal >= part.length);
	_cacheTotal -= part.length;
	_partsCache.remove(key);
	_partsLRU.erase(
		std::remove(begin(_partsLRU), end(_partsLRU), key),
		end(_partsLRU));
}

Instance::CachedResult Instance::fillFromCache(
		const DataRequest &request) {
	auto &partial = _partialResources[request.id];
	const auto index = partial.index;
	if (!index) {
		partial.index = uint32(_partialResources.size());
		return {};
	}
	auto i = _partsCache.upper_bound(
		KeyFromValues(partial.index, request.offset));
	if (i == begin(_partsCache)) {
		return {};
	}
	--i;
	if (ResourceIndexFromKey(i->first) != index) {
		return {};
	}
	const auto alreadyOffset = OffsetFromKey(i->first);
	const auto alreadyTill = alreadyOffset + i->second.length;
	if (alreadyTill <= request.offset) {
		return {};
	}
	auto till = alreadyTill;
	for (auto j = i + 1; j != end(_partsCache); ++j) {
		const auto offset = OffsetFromKey(j->first);
		if (ResourceIndexFromKey(j->first) != index || offset > till) {
			break;
		}
		till = offset + j->second.length;
		if (request.limit <= 0 || till >= request.offset + request.limit) {
			break;
		}
	}
	const auto length = (request.limit > 0) ? request.limit : (till - request.offset);
	if (till < request.offset + length) {
		return {};
	}
	auto result = [NSMutableData dataWithLength:length];
	auto from = request.offset;
	auto fill = length;
	auto bytes = static_cast<char*>([result mutableBytes]);
	for (auto j = i; j != end(_partsCache); ++j) {
		const auto offset = OffsetFromKey(j->first);
		const auto copy = std::min(fill, offset + j->second.length - from);
		Assert(copy > 0);
		Assert(from >= offset);
		memcpy(bytes, j->second.bytes.get() + (from - offset), copy);
		from += copy;
		fill -= copy;
		bytes += copy;

		const auto lru = std::find(begin(_partsLRU), end(_partsLRU), j->first);
		Assert(lru != end(_partsLRU));
		if (const auto next = lru + 1; next != end(_partsLRU)) {
			std::rotate(lru, next, end(_partsLRU));
		}

		if (!fill) {
			break;
		}
		Assert(fill > 0);
	}
	Assert(fill == 0);
	return { .mime = partial.mime, .data = result, .total = partial.total };
}

void Instance::processDataRequest(TaskPointer task, bool started) {
	if (!started) {
		_tasks.remove(task);
		return;
	}

	@autoreleasepool {

	NSString *url = task.request.URL.absoluteString;
	NSString *prefix = stdToNS(_dataDomain);
	if (![url hasPrefix:prefix]) {
		taskFail(task, 0);
		return;
	}

	const auto resourceId = std::string([[url substringFromIndex:[prefix length]] UTF8String]);
	auto prepared = DataRequest{
		.id = resourceId,
	};
	NSString *rangeHeader = [task.request valueForHTTPHeaderField:@"Range"];
	if (rangeHeader) {
		ParseRangeHeaderFor(prepared, std::string([rangeHeader UTF8String]));

		if (const auto cached = fillFromCache(prepared)) {
			taskDone(task, 0, cached.mime, cached.data, prepared.offset, cached.total);
			return;
		}
	}

	const auto index = ++_taskAutoincrement;
	_tasks[task] = Task{ .index = index, .started = crl::now() };

	const auto requestedOffset = prepared.offset;
	const auto requestedLimit = prepared.limit;
	prepared.done = crl::guard(this, [=](DataResponse resolved) {
		auto &stream = resolved.stream;
		if (!stream) {
			return taskFail(task, index);
		}
		const auto length = stream->size();
		Assert(length > 0);

		const auto offset = resolved.streamOffset;
		if (requestedOffset >= offset + length || offset > requestedOffset) {
			return taskFail(task, index);
		}

		auto bytes = std::unique_ptr<char[]>(new char[length]);
		const auto read = stream->read(bytes.get(), length);
		Assert(read == length);

		const auto useLength = (requestedLimit > 0)
			? std::min(requestedLimit, (offset + length - requestedOffset))
			: (offset + length - requestedOffset);

		const auto useBytes = bytes.get() + (requestedOffset - offset);
		const auto data = [NSData dataWithBytes:useBytes length:useLength];

		const auto mime = stream->mime();
		const auto total = resolved.totalSize ? resolved.totalSize : length;
		const auto i = _partialResources.find(resourceId);
		if (i != end(_partialResources)) {
			auto &partial = i->second;
			if (partial.mime.empty()) {
				partial.mime = mime;
			}
			if (!partial.total) {
				partial.total = total;
			}
			addToCache(partial.index, offset, { std::move(bytes), length });
		}
		taskDone(task, index, mime, data, requestedOffset, total);
	});
	const auto result = _dataRequestHandler
		? _dataRequestHandler(prepared)
		: DataResult::Failed;
	if (result == DataResult::Failed) {
		return taskFail(task, index);
	}

	}
}

void Instance::requestMediaPermission(
		PermissionType type,
		std::string origin,
		std::function<void(bool)> done) {
	const auto devices = (type == PermissionType::CameraAndMicrophone)
		? std::vector{ PermissionType::Camera, PermissionType::Microphone }
		: std::vector{ type };
	const auto cached = !origin.empty()
		&& std::ranges::all_of(devices, [&](PermissionType device) {
			return _allowedMedia.contains(std::pair(origin, device));
		});
	if (cached || !_permissionHandler) {
		done(cached);
		return;
	}
	const auto weak = base::make_weak(this);
	_permissionHandler(type, AnswerOnce([=, done = std::move(done)](
			bool allowed) {
		const auto granted = allowed && weak;
		if (granted && !origin.empty()) {
			for (const auto device : devices) {
				weak->_allowedMedia.emplace(origin, device);
			}
		}
		done(granted);
	}));
}

void Instance::compileRestrictedRules(
		const std::string &origin,
		const std::string &path) {
	const auto encoded = RestrictedContentRules(origin);
	const auto directory = [NSURL fileURLWithPath:
		[NSString stringWithUTF8String:path.c_str()]
		isDirectory:YES];
	const auto store = [WKContentRuleListStore storeWithURL:directory];
	if (!encoded || !store) {
		finishRestrictedRules(nil, nil);
		return;
	}
	const auto weak = base::make_weak(this);
	[store
		compileContentRuleListForIdentifier:@"tdesktop-web-proxy-restricted"
		encodedContentRuleList:encoded
		completionHandler:^(
				WKContentRuleList *rules,
				NSError *error) {
			if (rules) [rules retain];
			if (error) [error retain];
			crl::on_main([=] {
				if (weak) {
					weak->finishRestrictedRules(rules, error);
				}
				if (rules) [rules release];
				if (error) [error release];
			});
		}];
}

void Instance::finishRestrictedRules(
		WKContentRuleList *rules,
		NSError *error) {
	Expects(_restrictedRulesState == RestrictedRulesState::Pending);
	if (!rules) {
		if (error) {
			LOG(("WebView Error: Restricted content rules failed: %1").arg(
				QString::fromUtf8(error.localizedDescription.UTF8String)));
		}
		_restrictedRulesState = RestrictedRulesState::Failed;
		if (!_pendingNavigation.empty()) {
			_pendingNavigation.clear();
			[_handler navigationDone:NO];
		}
		return;
	}
	[_manager addContentRuleList:rules];
	_restrictedRulesState = RestrictedRulesState::Ready;
	if (!_pendingNavigation.empty()) {
		navigate(base::take(_pendingNavigation));
	}
}

void Instance::navigateNow(const std::string &url) {
	NSString *string = [NSString stringWithUTF8String:url.c_str()];
	NSURL *native = [NSURL URLWithString:string];
	[_webview loadRequest:[NSURLRequest requestWithURL:native]];
}

void Instance::navigate(std::string url) {
	if (_restrictedRulesState == RestrictedRulesState::Pending) {
		_pendingNavigation = std::move(url);
	} else if (_restrictedRulesState == RestrictedRulesState::Failed) {
		[_handler navigationDone:NO];
	} else {
		navigateNow(url);
	}
}

void Instance::navigateToData(std::string id) {
	auto full = std::string();
	full.reserve(_dataDomain.size() + id.size());
	full.append(_dataDomain);
	full.append(id);
	navigate(full);
}

void Instance::loadHtml(std::string html, std::string baseUrl) {
	NSString *string = [NSString stringWithUTF8String:html.c_str()];
	NSString *base = [NSString stringWithUTF8String:baseUrl.c_str()];
	NSURL *native = [NSURL URLWithString:base];
	[_webview loadHTMLString:string baseURL:native];
}

void Instance::reload() {
	if (_restrictedRulesState == RestrictedRulesState::Failed) {
		[_handler navigationDone:NO];
	} else if (_restrictedRulesState != RestrictedRulesState::Pending) {
		[_webview reload];
	}
}

void Instance::init(std::string js) {
	NSString *string = [NSString stringWithUTF8String:js.c_str()];
	WKUserScript *script = [[WKUserScript alloc] initWithSource:string injectionTime:WKUserScriptInjectionTimeAtDocumentStart forMainFrameOnly:YES];
	[_manager addUserScript:script];
}

void Instance::initAllFrames(std::string js) {
	NSString *string = [NSString stringWithUTF8String:js.c_str()];
	WKUserScript *script = [[WKUserScript alloc] initWithSource:string injectionTime:WKUserScriptInjectionTimeAtDocumentStart forMainFrameOnly:NO];
	[_manager addUserScript:script];
}

void Instance::eval(std::string js) {
	NSString *string = [NSString stringWithUTF8String:js.c_str()];
	[_webview evaluateJavaScript:string completionHandler:nil];
}

void Instance::focus() {
}

void Instance::setInteractionHandler(Fn<void()> handler) {
	if (_eventMonitor) {
		[NSEvent removeMonitor:_eventMonitor];
		_eventMonitor = nil;
	}
	_interactionHandler = std::move(handler);
	if (!_interactionHandler) {
		return;
	}
	const auto weak = base::make_weak(this);
	const auto mask = NSEventMaskLeftMouseDown
		| NSEventMaskRightMouseDown
		| NSEventMaskOtherMouseDown
		| NSEventMaskKeyDown;
	_eventMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:mask handler:^NSEvent*(NSEvent *event) {
		const auto that = weak.get();
		if (that && that->_interactionHandler) {
			NSView *webview = that->_webview;
			if (webview && event.window && event.window == [webview window]) {
				that->_interactionHandler();
				if (weak && ClosePopupsByPress(event, webview)) {
					return nil;
				}
			}
		}
		return event;
	}];
}

QWidget *Instance::widget() {
	return _widget.get();
}

void Instance::refreshNavigationHistoryState() {
	// Not needed here, there are events.
}

auto Instance::navigationHistoryState()
-> rpl::producer<NavigationHistoryState> {
	return _navigationHistoryState.value();
}

void Instance::setOpaqueBg(QColor opaqueBg) {
	if (@available(macOS 12.0, *)) {
		[_webview setValue: @NO forKey: @"drawsBackground"];
		[_webview setUnderPageBackgroundColor:[NSColor clearColor]];
	}
}

} // namespace

Available Availability() {
	return Available{
		.customSchemeRequests = true,
		.customRangeRequests = true,
		.customReferer = true,
	};
}

bool HiddenSupported() {
	return true;
}

bool KnownVulnerable() {
	return false;
}

bool SupportsEmbedAfterCreate() {
	return true;
}

bool SeparateStorageIdSupported() {
	return true;
}

std::unique_ptr<Interface> CreateInstance(Config config) {
	if (config.proxySettings) {
		if (config.proxySettings->type != ProxyType::SOCKS5
			|| !ProxyUri(*config.proxySettings)) {
			return nullptr;
		}
		if (@available(macOS 14.0, *)) {
		} else {
			return nullptr;
		}
	}
	if (!Supported()) {
		return nullptr;
	}
	auto result = std::make_unique<Instance>(std::move(config));
	if (result->failed()) {
		return nullptr;
	}
	return result;
}

std::string GenerateStorageToken() {
	return UuidToToken([NSUUID UUID]);
}

void ClearStorageDataByToken(const std::string &token) {
	if (@available(macOS 14, *)) {
		if (!token.empty() && token != LegacyStorageIdToken().toStdString()) {
			if (NSUUID *uuid = UuidFromToken(token)) {
				// removeDataStoreForIdentifier crashes without that (if not created first).
				WKWebViewConfiguration *configuration = [[WKWebViewConfiguration alloc] init];
				[configuration setWebsiteDataStore:[WKWebsiteDataStore dataStoreForIdentifier:uuid]];
				[configuration release];

				[WKWebsiteDataStore
					removeDataStoreForIdentifier:uuid
					completionHandler:^(NSError *error) {}];
				[uuid release];
			}
		}
	}
}

bool DeferTemporaryStorageRemoval(const QString &path) {
	return false;
}

void ClearStaleTemporaryStorage() {
}

} // namespace Webview
