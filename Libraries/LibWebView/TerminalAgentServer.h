/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteBuffer.h>
#include <AK/ByteString.h>
#include <AK/JsonObject.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/Optional.h>
#include <AK/RefPtr.h>
#include <AK/Vector.h>
#include <LibCore/LocalServer.h>
#include <LibCore/Notifier.h>
#include <LibCore/Socket.h>
#include <LibCore/Timer.h>
#include <LibWebView/Forward.h>
#include <LibWebView/TerminalWebView.h>

namespace WebView {

// Local Unix-domain JSON-RPC server embedded in TerminalWebView for AI agent co-browsing and automation.
// Exposes accessibility snapshots (@eN refs), DOM/a11y click/fill/focus/hover/select, keyboard & mouse injection,
// JS evaluation, screenshots, console logs, multi-tab control, find/zoom, and Ctrl+G element grab retrieval.
class WEBVIEW_API TerminalAgentServer final {
    AK_MAKE_NONCOPYABLE(TerminalAgentServer);

public:
    AK_ALLOC_WITH_KMALLOC;

    static constexpr StringView session_directory = "/tmp/ladybird-terminal"sv;

    struct AccessibilitySnapshotResult {
        ByteString tree;
        Vector<TerminalWebView::AccessibilityRef> refs;
    };

    static AccessibilitySnapshotResult build_accessibility_snapshot(ReadonlySpan<AccessibilityNodeData> nodes, bool interactive_only = false, Optional<int> max_depth = {});
    static bool is_native_text_control_outer_html(StringView outer_html);

    static ErrorOr<NonnullOwnPtr<TerminalAgentServer>> create(TerminalWebView&, Optional<ByteString> socket_path = {});
    ~TerminalAgentServer();

    ByteString const& socket_path() const { return m_socket_path; }
    ByteString const& metadata_path() const { return m_metadata_path; }

    void write_metadata();
    void write_grabbed_element();

private:
    struct ClientConnection {
        AK_ALLOC_WITH_KMALLOC;

        u64 id { 0 };
        NonnullOwnPtr<Core::LocalSocket> socket;
        ByteBuffer read_buffer;
        ByteBuffer write_buffer;
        size_t write_offset { 0 };
        RefPtr<Core::Notifier> write_notifier;
        bool closed { false };
    };

    TerminalAgentServer(TerminalWebView&, ByteString socket_path, ByteString metadata_path);

    ErrorOr<void> start();
    void accept_client(NonnullOwnPtr<Core::LocalSocket>);
    void handle_client_readable(u64 client_id);
    void flush_client_writes(u64 client_id);
    void disconnect_client(u64 client_id);
    ClientConnection* find_client(u64 client_id);

    void handle_request(u64 client_id, JsonObject const& request);
    void send_ok(u64 client_id, JsonValue const& request_id, JsonValue result);
    void send_error(u64 client_id, JsonValue const& request_id, StringView message);
    void send_raw_response(u64 client_id, JsonObject const& response);

    JsonObject build_status_json() const;

    // Request handlers
    void handle_snapshot(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_eval(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_click(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_fill(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_type(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_press(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_hover(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_focus(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_select(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_scroll(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_html(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_text(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_screenshot(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_console(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_navigate(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_load_html(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_wait(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_tabs(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_new_tab(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_switch_tab(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_close_tab(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_find(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_zoom(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_highlight(u64 client_id, JsonValue request_id, JsonObject const& params);
    void handle_grabbed(u64 client_id, JsonValue request_id);

    TerminalWebView& m_view;
    ByteString m_socket_path;
    ByteString m_metadata_path;
    ByteString m_grab_path;
    RefPtr<Core::LocalServer> m_server;
    Vector<NonnullOwnPtr<ClientConnection>> m_clients;
    u64 m_next_client_id { 1 };
    Vector<RefPtr<Core::Timer>> m_active_timers;
};

}
