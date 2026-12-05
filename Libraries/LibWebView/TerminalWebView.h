/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Array.h>
#include <AK/ByteBuffer.h>
#include <AK/ByteString.h>
#include <AK/JsonObject.h>
#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <LibCore/Forward.h>
#include <LibGfx/Rect.h>
#include <LibURL/URL.h>
#include <LibWebCommon/CSS/PreferredColorScheme.h>
#include <LibWebCommon/UIEvents/MouseButton.h>
#include <LibWebCommon/WebView/AccessibilityNodeData.h>
#include <LibWebCommon/WebView/Debugger.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/TerminalInputParser.h>

#include <termios.h>

namespace WebView {

class TerminalAgentServer;

// Extra tab hosted inside a TerminalWebView session. Shares the same terminal, event loop, and helper processes.
class WEBVIEW_API TerminalTabWebView final : public HeadlessWebView {
public:
    static NonnullOwnPtr<TerminalTabWebView> create(Core::AnonymousBuffer theme, Web::DevicePixelSize viewport_size, double device_pixel_ratio, Optional<CanonicalTraversable&> traversable = {});

    void set_device_pixel_ratio(double device_pixel_ratio) { m_device_pixel_ratio = device_pixel_ratio; }
    using HeadlessWebView::viewport_size;
    Function<void(i32 bitmap_id, Gfx::IntRect damage_rect)> on_presented_backing_store;

private:
    TerminalTabWebView(Core::AnonymousBuffer theme, Web::DevicePixelSize viewport_size, double device_pixel_ratio);
    virtual void did_accept_presented_backing_store(i32 bitmap_id, Gfx::IntRect damage_rect) override;
};

// A view that shows its page in the terminal it was started from: frames as Kitty graphics, and the terminal's mouse
// and keyboard reports as input. Supports multiple tabs, interactive find/zoom/element-grab, and a local Unix-socket
// agent control server. The last row of the terminal is a status line.
class WEBVIEW_API TerminalWebView final : public HeadlessWebView {
public:
    struct AccessibilityRef {
        ByteString ref;
        i64 node_id { 0 };
        Vector<i64> ancestor_node_ids;
        ByteString role;
        ByteString name;
        ByteString value;
        ByteString url;
        Gfx::IntRect bounds;
        bool is_editable { false };
        bool is_disabled { false };
        bool is_focused { false };
        bool is_selected { false };
    };

    struct ConsoleEntry {
        i64 timestamp_ms { 0 };
        ByteString level;
        ByteString text;
        bool is_error { false };
    };

    struct GrabbedElement {
        u64 tab_id { 0 };
        i64 node_id { 0 };
        ByteString url;
        ByteString title;
        ByteString outer_html;
        ByteString preview;
        i64 grabbed_at_ms { 0 };
    };

    struct PendingJsEval {
        u64 id { 0 };
        String script;
        Function<void(DebuggerValue const&)> on_result;
        Function<void(StringView)> on_error;
    };

    struct Tab {
        u64 id { 0 };
        HeadlessWebView* view { nullptr };
        OwnPtr<TerminalTabWebView> owned_view;
        bool is_root_tab { false };
        Vector<ConsoleEntry> console_entries;
        Vector<AccessibilityRef> accessibility_refs;
        size_t find_current_match { 0 };
        Optional<size_t> find_total_matches;
        Vector<Function<void(URL::URL const&)>> pending_load_waiters;
        Vector<Function<void(EncodedAccessibilityTree const&)>> pending_a11y_tree_callbacks;
        Vector<Function<void(String)>> pending_dom_html_callbacks;
        Vector<PendingJsEval> js_eval_queue;
        bool js_eval_in_flight { false };
        u64 next_js_eval_id { 1 };
    };

    // Keeps the terminal for drawing, and sends what this process and every helper it starts would print there to a
    // log file instead. Must run before any helper process is started.
    static ErrorOr<void> take_over_terminal();

    static ErrorOr<NonnullOwnPtr<TerminalWebView>> create(Core::AnonymousBuffer theme, double device_pixel_ratio, Optional<ByteString> control_socket_path = {});
    virtual ~TerminalWebView() override;

    // Multi-tab management (usable by both human shortcuts and TerminalAgentServer).
    Vector<Tab>& tabs() { return m_tabs; }
    Vector<Tab> const& tabs() const { return m_tabs; }
    Tab* active_tab();
    Tab const* active_tab() const;
    Tab* find_tab(Optional<u64> tab_id);
    HeadlessWebView& active_view();
    HeadlessWebView const& active_view() const;

    u64 open_tab(URL::URL const& url, bool activate = true, Optional<CanonicalTraversable&> traversable = {});
    bool switch_tab(u64 tab_id);
    bool close_tab(Optional<u64> tab_id = {});

    // Agent co-browsing state & helpers.
    void set_agent_controlled(bool controlled, ByteString action_label = {});
    bool is_agent_controlled() const { return m_agent_controlled; }
    ByteString const& agent_action_label() const { return m_agent_action_label; }

    Optional<GrabbedElement> const& last_grabbed_element() const { return m_last_grabbed_element; }
    void set_last_grabbed_element(GrabbedElement);

    double device_pixel_ratio() const { return m_device_pixel_ratio; }
    Gfx::IntSize active_page_pixel_size() const { return m_pane_geometry.page_pixel_size(); }
    ByteString const& control_socket_path() const;
    ByteString const& tty_path() const { return m_tty_path; }

    void open_url(StringView, Optional<u64> tab_id = {});
    void show_notice(ByteString);
    void quit();
    void notify_session_state_changed();
    void force_full_redraw();

    void request_accessibility_tree_for_tab(u64 tab_id, Function<void(EncodedAccessibilityTree const&)>);
    void request_dom_node_html_for_tab(u64 tab_id, Web::UniqueNodeID node_id, bool inner, Function<void(String)>);
    u64 evaluate_js_for_tab(u64 tab_id, String const& script, Function<void(DebuggerValue const&)> on_result, Function<void(StringView)> on_error);
    void cancel_js_eval_for_tab(u64 tab_id, u64 eval_id);
    void wait_for_load_for_tab(u64 tab_id, Function<void(URL::URL const&)>);

private:
    struct PaneGeometry {
        int rows { 0 };
        int columns { 0 };
        Gfx::IntSize pixel_size;

        int cell_width() const { return columns > 0 ? pixel_size.width() / columns : 0; }
        int cell_height() const { return rows > 0 ? pixel_size.height() / rows : 0; }
        // Everything but the last row, which holds the status line.
        Gfx::IntSize page_pixel_size() const { return { columns * cell_width(), (rows - 1) * cell_height() }; }
    };

    enum class GraphicsTransmission : u8 {
        TemporaryFile,
        Direct,
    };

    enum class PromptMode : u8 {
        None,
        Url,
        Find,
        Grab,
    };

    TerminalWebView(Core::AnonymousBuffer theme, Web::DevicePixelSize viewport_size, double device_pixel_ratio);

    static PaneGeometry query_pane_geometry();
    void configure_tab_callbacks(u64 tab_id, HeadlessWebView& view);
    void pump_js_eval_queue(u64 tab_id);

    // ^ViewImplementation
    virtual void did_accept_presented_backing_store(i32 bitmap_id, Gfx::IntRect damage_rect) override;

    void enter_terminal_modes();
    void leave_terminal_modes();
    void write_to_terminal(StringView);
    void copy_to_terminal_clipboard(StringView);

    void apply_pane_geometry();

    void schedule_frame_flush();
    void flush_frame();
    ErrorOr<void> transmit_frame(Gfx::Bitmap const&);
    ErrorOr<void> send_image_data(StringView keys, ReadonlyBytes pixels);

    void handle_input(TerminalInput const&);
    void handle_mouse_report(TerminalMouseReport const&);
    void handle_key_report(TerminalKeyReport const&);
    bool handle_browser_shortcut(TerminalKeyReport const&);
    void handle_url_prompt_key(TerminalKeyReport const&);
    void handle_find_prompt_key(TerminalKeyReport const&);
    void handle_command(TerminalCommand const&);

    void open_url_prompt();
    void open_find_prompt();
    void close_find_prompt();
    void enter_grab_mode();
    void exit_grab_mode();
    void draw_status_line();

    struct termios m_original_terminal_attributes {};
    bool m_terminal_modes_entered { false };
    RefPtr<Core::Notifier> m_input_notifier;
    Vector<int> m_signal_handler_ids;
    TerminalInputParser m_input_parser;
    bool m_terminal_reports_key_releases { false };
    Array<bool, 256> m_key_is_down_in_page {};
    ByteString m_tty_path;

    PaneGeometry m_pane_geometry;

    bool m_frame_flush_scheduled { false };
    bool m_frame_needs_full_redraw { true };
    Optional<Gfx::IntRect> m_pending_damage;
    ByteBuffer m_frame_pixels;
    u64 m_image_data_transmissions { 0 };
    GraphicsTransmission m_graphics_transmission { GraphicsTransmission::TemporaryFile };
    bool m_sends_damaged_rectangles { false };
    Optional<u32> m_displayed_image_id;
    Gfx::IntSize m_displayed_image_size;

    Web::UIEvents::MouseButton m_held_mouse_buttons { Web::UIEvents::MouseButton::None };
    Web::UIEvents::MouseButton m_last_pressed_mouse_button { Web::UIEvents::MouseButton::None };
    Gfx::IntPoint m_last_press_position;
    MonotonicTime m_last_press_time { MonotonicTime::now_coarse() };
    int m_click_count { 0 };

    Vector<Tab> m_tabs;
    u64 m_next_tab_id { 1 };
    u64 m_active_tab_id { 1 };
    bool m_root_tab_closed { false };

    PromptMode m_prompt_mode { PromptMode::None };
    ByteString m_prompt_text;
    ByteString m_notice;
    RefPtr<Core::Timer> m_notice_timer;
    ByteString m_drawn_status_line;

    bool m_agent_controlled { false };
    ByteString m_agent_action_label;
    Optional<Web::CSS::PreferredColorScheme> m_terminal_color_scheme;
    Optional<GrabbedElement> m_last_grabbed_element;
    OwnPtr<TerminalAgentServer> m_agent_server;
};

}
