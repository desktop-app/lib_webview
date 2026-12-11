// This file is part of Desktop App Toolkit,
// a set of libraries for developing nice desktop applications.
//
// For license and copyright information please follow this link:
// https://github.com/desktop-app/legal/blob/master/LEGAL
//
#include "webview/platform/linux/webview_linux_webkitgtk_library.h"

#include "base/platform/linux/base_linux_library.h"

namespace Webview::WebKitGTK::Library {

ResolveResult Resolve(Platform platform) {
	const auto lib = base::Platform::LoadLibrary("libwebkitgtk-6.0.so.4", RTLD_NODELETE)
		?: base::Platform::LoadLibrary("libwebkit2gtk-4.1.so.0", RTLD_NODELETE)
		?: base::Platform::LoadLibrary("libwebkit2gtk-4.0.so.37", RTLD_NODELETE);
	const auto result = lib
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_init_check)
		&& LOAD_LIBRARY_SYMBOL(lib, gdk_set_allowed_backends)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_application_new)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_widget_get_type)
		&& (LOAD_LIBRARY_SYMBOL(lib, gtk_window_set_child)
			|| (LOAD_LIBRARY_SYMBOL(lib, gtk_container_get_type)
			&& LOAD_LIBRARY_SYMBOL(lib, gtk_container_add)))
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_window_new)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_window_set_application)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_window_set_title)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_window_set_decorated)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_window_get_default_size)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_window_set_default_size)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_window_set_startup_id)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_window_present)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_window_fullscreen)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_window_unfullscreen)
		&& (LOAD_LIBRARY_SYMBOL(lib, gtk_window_is_fullscreen)
			|| LOAD_LIBRARY_SYMBOL(lib, gdk_window_get_state))
		&& (LOAD_LIBRARY_SYMBOL(lib, gtk_window_destroy)
			|| LOAD_LIBRARY_SYMBOL(lib, gtk_widget_destroy))
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_widget_realize)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_widget_set_visible)
		&& (LOAD_LIBRARY_SYMBOL(lib, gtk_widget_set_can_target)
			|| LOAD_LIBRARY_SYMBOL(lib, gtk_widget_set_sensitive))
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_widget_grab_focus)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_window_get_type)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_widget_get_display)
		&& LOAD_LIBRARY_SYMBOL(lib, gdk_display_sync)
		&& (LOAD_LIBRARY_SYMBOL(lib, gtk_native_get_surface)
			|| LOAD_LIBRARY_SYMBOL(lib, gtk_widget_get_window))
		&& ((LOAD_LIBRARY_SYMBOL(lib, gdk_surface_get_width)
				&& LOAD_LIBRARY_SYMBOL(lib, gdk_surface_get_height))
			|| LOAD_LIBRARY_SYMBOL(lib, gtk_window_get_size))
		&& (LOAD_LIBRARY_SYMBOL(lib, gdk_display_is_composited)
			|| LOAD_LIBRARY_SYMBOL(lib, gdk_screen_is_composited))
		&& (LOAD_LIBRARY_SYMBOL(lib, gtk_widget_add_css_class)
			|| (LOAD_LIBRARY_SYMBOL(lib, gtk_widget_get_style_context)
				&& LOAD_LIBRARY_SYMBOL(lib, gtk_style_context_add_class)))
		&& (LOAD_LIBRARY_SYMBOL(lib, gtk_style_context_add_provider_for_display)
			|| LOAD_LIBRARY_SYMBOL(lib, gtk_style_context_add_provider_for_screen))
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_style_provider_get_type)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_settings_get_default)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_widget_queue_resize)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_widget_set_size_request)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_css_provider_new)
		&& (LOAD_LIBRARY_SYMBOL(lib, gtk_css_provider_load_from_string)
			|| LOAD_LIBRARY_SYMBOL(lib, gtk_css_provider_load_from_data))
		&& ((LOAD_LIBRARY_SYMBOL(lib, gtk_uri_launcher_new)
				&& LOAD_LIBRARY_SYMBOL(lib, gtk_uri_launcher_launch))
			|| LOAD_LIBRARY_SYMBOL(lib, gtk_show_uri_on_window)
			|| LOAD_LIBRARY_SYMBOL(lib, gtk_show_uri))
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_event_controller_get_type)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_event_controller_set_propagation_phase)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_event_controller_reset)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_gesture_set_state)
		&& LOAD_LIBRARY_SYMBOL(lib, gtk_gesture_get_device)
		&& LOAD_LIBRARY_SYMBOL(lib, gdk_event_get_event_type)
		&& LOAD_LIBRARY_SYMBOL(lib, gdk_event_get_device)
		&& LOAD_LIBRARY_SYMBOL(lib, gdk_event_get_time)
		&& (LOAD_LIBRARY_SYMBOL(lib, gdk_toplevel_begin_move)
			|| LOAD_LIBRARY_SYMBOL(lib, gdk_window_begin_move_drag_for_device))
		&& (LOAD_LIBRARY_SYMBOL(lib, gdk_toplevel_begin_resize)
			|| LOAD_LIBRARY_SYMBOL(lib, gdk_window_begin_resize_drag_for_device))
		&& (LOAD_LIBRARY_SYMBOL(lib, gdk_toplevel_size_set_shadow_width)
			|| LOAD_LIBRARY_SYMBOL(lib, gdk_window_set_shadow_width))
		&& LOAD_LIBRARY_SYMBOL(lib, jsc_value_to_string)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_get_major_version)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_get_minor_version)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_get_micro_version)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_navigation_policy_decision_get_type)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_navigation_policy_decision_get_navigation_action)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_navigation_action_get_request)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_uri_request_get_uri)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_policy_decision_ignore)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_response_policy_decision_get_type)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_response_policy_decision_get_response)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_uri_response_get_mime_type)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_script_dialog_ref)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_script_dialog_unref)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_script_dialog_get_dialog_type)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_script_dialog_get_message)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_script_dialog_confirm_set_confirmed)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_script_dialog_prompt_get_default_text)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_script_dialog_prompt_set_text)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_web_view_get_type)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_web_view_get_user_content_manager)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_web_view_get_uri)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_web_view_get_title)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_web_view_can_go_back)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_web_view_can_go_forward)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_user_content_manager_register_script_message_handler)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_web_view_get_settings)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_settings_set_enable_developer_extras)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_settings_set_auto_load_images)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_settings_set_enable_dns_prefetching)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_settings_set_enable_fullscreen)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_settings_set_enable_html5_database)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_settings_set_enable_html5_local_storage)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_settings_set_enable_hyperlink_auditing)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_settings_set_enable_media)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_settings_set_enable_media_stream)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_settings_set_enable_offline_web_application_cache)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_settings_set_enable_page_cache)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_settings_set_enable_webaudio)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_settings_set_enable_webgl)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_settings_set_javascript_can_access_clipboard)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_settings_set_javascript_can_open_windows_automatically)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_settings_set_media_playback_requires_user_gesture)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_web_view_set_is_muted)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_web_view_load_uri)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_web_view_load_alternate_html)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_web_view_reload_bypass_cache)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_user_script_new)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_user_content_manager_add_script)
		&& (LOAD_LIBRARY_SYMBOL(lib, webkit_web_view_evaluate_javascript)
			|| LOAD_LIBRARY_SYMBOL(lib, webkit_web_view_run_javascript))
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_web_view_set_background_color)
		&& (LOAD_LIBRARY_SYMBOL(lib, webkit_network_session_new)
			|| (LOAD_LIBRARY_SYMBOL(lib, webkit_web_view_new_with_context)
				&& LOAD_LIBRARY_SYMBOL(lib, webkit_website_data_manager_new)
				&& LOAD_LIBRARY_SYMBOL(lib, webkit_web_context_new_with_website_data_manager)))
		&& (LOAD_LIBRARY_SYMBOL(lib, webkit_network_session_new_ephemeral)
			|| LOAD_LIBRARY_SYMBOL(lib, webkit_website_data_manager_new_ephemeral))
		&& (LOAD_LIBRARY_SYMBOL(lib, webkit_network_session_get_cookie_manager)
			|| LOAD_LIBRARY_SYMBOL(lib, webkit_website_data_manager_get_cookie_manager))
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_cookie_manager_set_accept_policy)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_download_cancel)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_geolocation_permission_request_get_type)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_permission_request_allow)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_permission_request_deny)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_user_media_permission_request_get_type)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_user_media_permission_is_for_audio_device)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_user_media_permission_is_for_video_device)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_authentication_request_cancel)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_network_proxy_settings_new)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_network_proxy_settings_free)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_authentication_request_authenticate)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_authentication_request_get_host)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_authentication_request_get_port)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_credential_new)
		&& LOAD_LIBRARY_SYMBOL(lib, webkit_credential_free);
	if (!result) {
		return ResolveResult::NoLibrary;
	}
	LOAD_LIBRARY_SYMBOL(lib, gtk_window_resize);
	LOAD_LIBRARY_SYMBOL(lib, gtk_widget_show_all);
	LOAD_LIBRARY_SYMBOL(lib, gdk_window_get_width);
	LOAD_LIBRARY_SYMBOL(lib, gdk_window_get_height);
	LOAD_LIBRARY_SYMBOL(lib, gtk_widget_get_screen);
	LOAD_LIBRARY_SYMBOL(lib, gtk_widget_set_visual);
	LOAD_LIBRARY_SYMBOL(lib, gtk_native_get_type);
	LOAD_LIBRARY_SYMBOL(lib, gtk_widget_add_controller);
	LOAD_LIBRARY_SYMBOL(lib, gtk_gesture_click_new);
	LOAD_LIBRARY_SYMBOL(lib, gtk_event_controller_key_new);
	LOAD_LIBRARY_SYMBOL(lib, gtk_event_controller_get_current_event_time);
	LOAD_LIBRARY_SYMBOL(lib, gdk_screen_get_rgba_visual);
	LOAD_LIBRARY_SYMBOL(lib, gdk_screen_get_resolution);
	LOAD_LIBRARY_SYMBOL(lib, gdk_event_get_button);
	LOAD_LIBRARY_SYMBOL(lib, gdk_event_get_coords);
	LOAD_LIBRARY_SYMBOL(lib, gdk_event_get_root_coords);
	LOAD_LIBRARY_SYMBOL(lib, gdk_toplevel_get_type);
	LOAD_LIBRARY_SYMBOL(lib, gdk_toplevel_size_get_bounds);
	LOAD_LIBRARY_SYMBOL(lib, gdk_toplevel_size_set_size);
	LOAD_LIBRARY_SYMBOL(lib, gdk_toplevel_size_set_min_size);
	LOAD_LIBRARY_SYMBOL(lib, webkit_javascript_result_get_js_value);
	LOAD_LIBRARY_SYMBOL(lib, webkit_website_data_manager_new);
	LOAD_LIBRARY_SYMBOL(lib, webkit_website_data_manager_new_ephemeral);
	LOAD_LIBRARY_SYMBOL(lib, webkit_website_data_manager_set_network_proxy_settings);
	LOAD_LIBRARY_SYMBOL(lib, webkit_network_session_set_proxy_settings);
	LOAD_LIBRARY_SYMBOL(lib, webkit_web_context_new_with_website_data_manager);
	LOAD_LIBRARY_SYMBOL(lib, webkit_web_context_set_sandbox_enabled);
	LOAD_LIBRARY_SYMBOL(lib, webkit_web_view_get_default_content_security_policy);
	LOAD_LIBRARY_SYMBOL(
		lib,
		webkit_response_policy_decision_is_main_frame_main_resource);
	LOAD_LIBRARY_SYMBOL(lib, webkit_settings_set_enable_webrtc);
	LOAD_LIBRARY_SYMBOL(lib, webkit_clipboard_permission_request_get_type);
	LOAD_LIBRARY_SYMBOL(lib, gdk_x11_surface_get_type);
	LOAD_LIBRARY_SYMBOL(lib, gdk_x11_window_get_type);
	LOAD_LIBRARY_SYMBOL(lib, gdk_wayland_toplevel_get_type);
	LOAD_LIBRARY_SYMBOL(lib, gdk_wayland_window_get_type);
	LOAD_LIBRARY_SYMBOL(lib, gdk_x11_surface_get_xid);
	LOAD_LIBRARY_SYMBOL(lib, gdk_x11_window_get_xid);
	LOAD_LIBRARY_SYMBOL(lib, gdk_x11_display_get_xdisplay);
	LOAD_LIBRARY_SYMBOL(lib, XChangeWindowAttributes);
	LOAD_LIBRARY_SYMBOL(lib, XSetInputFocus);
	LOAD_LIBRARY_SYMBOL(lib, gdk_x11_surface_set_frame_sync_enabled);
	LOAD_LIBRARY_SYMBOL(lib, gdk_x11_window_set_frame_sync_enabled);
	LOAD_LIBRARY_SYMBOL(lib, gdk_x11_get_server_time);
	LOAD_LIBRARY_SYMBOL(lib, gdk_wayland_toplevel_export_handle);
	LOAD_LIBRARY_SYMBOL(lib, gdk_wayland_window_export_handle);
	LOAD_LIBRARY_SYMBOL(lib, gdk_wayland_window_announce_csd);
	LOAD_LIBRARY_SYMBOL(lib, gtk_graphics_offload_new);

	switch (platform) {
	case Platform::Wayland:
		gdk_set_allowed_backends("wayland");
		break;
	case Platform::X11:
		gdk_set_allowed_backends("x11");
		break;
	}
	return gtk_init_check(0, 0)
		? ResolveResult::Success
		: ResolveResult::CantInit;
}

} // namespace Webview::WebKitGTK::Library
