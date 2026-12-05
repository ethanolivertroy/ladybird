/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Base64.h>
#include <AK/CharacterTypes.h>
#include <AK/NeverDestroyed.h>
#include <AK/StringBuilder.h>
#include <AK/Utf8View.h>
#include <LibCore/EventLoop.h>
#include <LibCore/File.h>
#include <LibCore/Notifier.h>
#include <LibCore/System.h>
#include <LibCore/Timer.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/SharedImageBuffer.h>
#include <LibWebCommon/Page/InputEvent.h>
#include <LibWebCommon/WebView/ConsoleOutput.h>
#include <LibWebView/Application.h>
#include <LibWebView/PageBackingStores.h>
#include <LibWebView/TerminalAgentServer.h>
#include <LibWebView/TerminalWebView.h>
#include <LibWebView/URL.h>

#include <fcntl.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace WebView {

using Web::UIEvents::KeyCode;
using Web::UIEvents::KeyModifier;
using Web::UIEvents::MouseButton;

static int s_terminal_fd = -1;
static NeverDestroyed<ByteString> s_log_path;

// One wheel report from the terminal scrolls one line, as terminals send a report for each line a wheel or touchpad
// scrolls.
static constexpr double wheel_pixels_per_terminal_wheel_report = 40;

static constexpr auto double_click_interval = AK::Duration::from_milliseconds(500);
static constexpr int double_click_distance_in_device_pixels = 4;

static constexpr size_t max_console_entries_per_tab = 500;

// The Kitty keyboard protocol's flags.
static constexpr u32 keyboard_protocol_disambiguates_escape_codes = 1;
static constexpr u32 keyboard_protocol_reports_event_types = 2;
static constexpr u32 keyboard_protocol_reports_all_keys_as_escape_codes = 8;
static constexpr u32 keyboard_protocol_reports_associated_text = 16;
static constexpr u32 requested_keyboard_protocol_flags = keyboard_protocol_disambiguates_escape_codes
    | keyboard_protocol_reports_event_types
    | keyboard_protocol_reports_all_keys_as_escape_codes
    | keyboard_protocol_reports_associated_text;

static constexpr auto delete_all_images = "\x1b_Ga=d,d=A,q=2\x1b\\"sv;
static constexpr auto query_pane_pixel_size = "\x1b[14t"sv;

static constexpr u32 first_image_id = 1;
// Raw bytes per chunk of an image sent inline, which base64 makes the protocol's largest chunk of 4096 bytes.
static constexpr size_t direct_transmission_raw_chunk_size = 3072;
static constexpr size_t direct_transmission_flush_size = 256 * KiB;

static ByteString temporary_frame_path(u64 transmission_number)
{
    // The terminal only reads image files whose path names them as such, in a temporary directory.
    return ByteString::formatted("/tmp/tty-graphics-protocol-ladybird-{}-{}.rgb", getpid(), transmission_number);
}

static void append_graphics_command(StringBuilder& builder, StringView keys, StringView payload)
{
    builder.appendff("\x1b_G{};{}\x1b\\", keys, payload);
}

static StringView console_log_level_name(JS::ConsoleLogLevel level)
{
    switch (level) {
    case JS::ConsoleLogLevel::Assert:
        return "assert"sv;
    case JS::ConsoleLogLevel::Count:
        return "count"sv;
    case JS::ConsoleLogLevel::CountReset:
        return "countReset"sv;
    case JS::ConsoleLogLevel::Debug:
        return "debug"sv;
    case JS::ConsoleLogLevel::Dir:
        return "dir"sv;
    case JS::ConsoleLogLevel::DirXML:
        return "dirxml"sv;
    case JS::ConsoleLogLevel::Error:
        return "error"sv;
    case JS::ConsoleLogLevel::Group:
        return "group"sv;
    case JS::ConsoleLogLevel::GroupCollapsed:
        return "groupCollapsed"sv;
    case JS::ConsoleLogLevel::Info:
        return "info"sv;
    case JS::ConsoleLogLevel::Log:
        return "log"sv;
    case JS::ConsoleLogLevel::TimeEnd:
        return "timeEnd"sv;
    case JS::ConsoleLogLevel::TimeLog:
        return "timeLog"sv;
    case JS::ConsoleLogLevel::Table:
        return "table"sv;
    case JS::ConsoleLogLevel::Trace:
        return "trace"sv;
    case JS::ConsoleLogLevel::Warn:
        return "warn"sv;
    }
    return "log"sv;
}

static ByteString format_console_argument(JsonValue const& arg)
{
    if (arg.is_string())
        return arg.as_string().to_byte_string();
    if (arg.is_object()) {
        auto const& obj = arg.as_object();
        if (auto type = obj.get_string("type"sv); type.has_value()) {
            if (*type == "undefined"sv)
                return "undefined";
            if (*type == "null"sv)
                return "null";
            if (*type == "string"sv || *type == "number"sv || *type == "boolean"sv || *type == "bigint"sv) {
                if (auto val = obj.get("value"sv); val.has_value()) {
                    if (val->is_string())
                        return val->as_string().to_byte_string();
                    return val->serialized().to_byte_string();
                }
            }
            if (auto cls = obj.get_string("class"sv); cls.has_value() && !cls->is_empty())
                return ByteString::formatted("[{}]", *cls);
        }
    }
    return arg.serialized().to_byte_string();
}

static ByteString make_single_line_preview(StringView text, size_t max_chars = 120)
{
    StringBuilder builder;
    bool prev_space = false;
    size_t count = 0;
    for (auto cp : Utf8View { text }) {
        if (cp == '\n' || cp == '\r' || cp == '\t' || cp == ' ') {
            if (!prev_space && count > 0) {
                builder.append(' ');
                ++count;
                prev_space = true;
            }
        } else if (cp >= ' ' && cp != 0x7f) {
            builder.append_code_point(cp);
            ++count;
            prev_space = false;
        }
        if (count >= max_chars) {
            builder.append("..."sv);
            break;
        }
    }
    return builder.to_byte_string().trim_whitespace();
}

NonnullOwnPtr<TerminalTabWebView> TerminalTabWebView::create(Core::AnonymousBuffer theme, Web::DevicePixelSize viewport_size, double device_pixel_ratio, Optional<CanonicalTraversable&> traversable)
{
    auto view = adopt_own(*new TerminalTabWebView(move(theme), viewport_size, device_pixel_ratio));
    view->initialize_tab(Web::HTML::VisibilityState::Visible, traversable);
    view->set_presents_from_cpu_memory(true);
    return view;
}

TerminalTabWebView::TerminalTabWebView(Core::AnonymousBuffer theme, Web::DevicePixelSize viewport_size, double device_pixel_ratio)
    : HeadlessWebView(move(theme), viewport_size)
{
    m_device_pixel_ratio = device_pixel_ratio;
}

void TerminalTabWebView::did_accept_presented_backing_store(i32 bitmap_id, Gfx::IntRect damage_rect)
{
    if (on_presented_backing_store)
        on_presented_backing_store(bitmap_id, damage_rect);
}

ErrorOr<void> TerminalWebView::take_over_terminal()
{
    if (!TRY(Core::System::isatty(STDIN_FILENO)) || !TRY(Core::System::isatty(STDOUT_FILENO)))
        return Error::from_string_literal("Terminal mode needs to run in a terminal");

    s_terminal_fd = TRY(Core::System::dup(STDOUT_FILENO));
    TRY(Core::System::fcntl(s_terminal_fd, F_SETFD, FD_CLOEXEC));

    *s_log_path = ByteString::formatted("/tmp/ladybird-terminal-{}.log", getpid());
    auto log_fd = TRY(Core::System::open(*s_log_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644));

    auto message = ByteString::formatted("Ladybird logs to {}\r\n", *s_log_path);
    (void)Core::System::write(s_terminal_fd, message.bytes());

    // Helper processes inherit these, so what any of them prints goes to the log rather than over the page.
    if (::dup2(log_fd, STDOUT_FILENO) < 0 || ::dup2(log_fd, STDERR_FILENO) < 0)
        return Error::from_syscall("dup2"sv, errno);
    TRY(Core::System::close(log_fd));
    return {};
}

TerminalWebView::PaneGeometry TerminalWebView::query_pane_geometry()
{
    struct winsize size {};
    if (ioctl(s_terminal_fd, TIOCGWINSZ, &size) < 0)
        return {};
    return { .rows = size.ws_row, .columns = size.ws_col, .pixel_size = { size.ws_xpixel, size.ws_ypixel } };
}

ErrorOr<NonnullOwnPtr<TerminalWebView>> TerminalWebView::create(Core::AnonymousBuffer theme, double device_pixel_ratio, Optional<ByteString> control_socket_path)
{
    if (s_terminal_fd < 0)
        return Error::from_string_literal("The terminal must be taken over before a terminal view is created");

    auto geometry = query_pane_geometry();
    auto page_pixel_size = geometry.page_pixel_size();
    if (page_pixel_size.is_empty())
        page_pixel_size = { 800, 600 };

    auto view = adopt_own(*new TerminalWebView(move(theme), page_pixel_size.to_type<Web::DevicePixels>(), device_pixel_ratio));
    if (char const* tty = ::ttyname(s_terminal_fd))
        view->m_tty_path = tty;
    else if (char const* stdin_tty = ::ttyname(STDIN_FILENO))
        view->m_tty_path = stdin_tty;

    view->m_pane_geometry = geometry;
    view->enter_terminal_modes();
    view->initialize_tab(Web::HTML::VisibilityState::Visible);
    view->set_presents_from_cpu_memory(true);

    u64 root_tab_id = view->m_next_tab_id++;
    Tab root_tab;
    root_tab.id = root_tab_id;
    root_tab.view = view.ptr();
    root_tab.is_root_tab = true;
    view->m_tabs.append(move(root_tab));
    view->m_active_tab_id = root_tab_id;
    view->configure_tab_callbacks(root_tab_id, *view);

    view->m_agent_server = TRY(TerminalAgentServer::create(*view, move(control_socket_path)));

    view->show_notice(ByteString::formatted("logging to {}", *s_log_path));
    view->notify_session_state_changed();
    return view;
}

TerminalWebView::TerminalWebView(Core::AnonymousBuffer theme, Web::DevicePixelSize viewport_size, double device_pixel_ratio)
    : HeadlessWebView(move(theme), viewport_size)
{
    m_device_pixel_ratio = device_pixel_ratio;
}

TerminalWebView::~TerminalWebView()
{
    m_agent_server = nullptr;
    m_notice_timer = nullptr;
    for (auto& tab : m_tabs) {
        if (tab.view) {
            tab.view->on_title_change = nullptr;
            tab.view->on_url_change = nullptr;
            tab.view->on_loading_state_change = nullptr;
            tab.view->on_load_finish = nullptr;
            tab.view->on_console_message = nullptr;
            tab.view->on_find_in_page = nullptr;
            tab.view->on_accessibility_tree_received = nullptr;
            tab.view->on_received_dom_node_html = nullptr;
            tab.view->on_received_js_console_result = nullptr;
            tab.view->on_new_web_view = nullptr;
            if (tab.owned_view) {
                tab.owned_view->on_presented_backing_store = nullptr;
                tab.owned_view->on_close = nullptr;
            }
        }
    }
    m_tabs.clear();
    leave_terminal_modes();
}

void TerminalWebView::configure_tab_callbacks(u64 tab_id, HeadlessWebView& view)
{
    view.start_sending_console_output(true, true);

    view.on_title_change = [this, tab_id](auto const&) {
        if (m_active_tab_id == tab_id)
            draw_status_line();
        notify_session_state_changed();
    };

    view.on_url_change = [this, tab_id](auto const&) {
        if (m_active_tab_id == tab_id)
            draw_status_line();
        notify_session_state_changed();
    };

    view.on_loading_state_change = [this, tab_id](bool) {
        if (m_active_tab_id == tab_id)
            draw_status_line();
        notify_session_state_changed();
    };

    view.on_load_finish = [this, tab_id](URL::URL const& url) {
        if (auto* tab = find_tab(tab_id)) {
            auto waiters = move(tab->pending_load_waiters);
            for (auto& waiter : waiters) {
                if (waiter)
                    waiter(url);
            }
        }
        if (m_active_tab_id == tab_id)
            draw_status_line();
        notify_session_state_changed();
    };

    view.on_console_message = [this, tab_id](ConsoleOutput output) {
        auto* tab = find_tab(tab_id);
        if (!tab)
            return;

        ConsoleEntry entry;
        entry.timestamp_ms = output.timestamp.milliseconds_since_epoch();

        output.output.visit(
            [&](ConsoleLog const& log) {
                entry.level = console_log_level_name(log.level);
                entry.is_error = (log.level == JS::ConsoleLogLevel::Error || log.level == JS::ConsoleLogLevel::Assert);
                StringBuilder sb;
                for (size_t i = 0; i < log.arguments.size(); ++i) {
                    if (i > 0)
                        sb.append(' ');
                    sb.append(format_console_argument(log.arguments[i]));
                }
                entry.text = sb.to_byte_string();
            },
            [&](ConsoleError const& error) {
                entry.level = "error";
                entry.is_error = true;
                if (!error.name.is_empty() && !error.message.is_empty())
                    entry.text = ByteString::formatted("{}: {}", error.name, error.message);
                else if (!error.message.is_empty())
                    entry.text = error.message.to_byte_string();
                else
                    entry.text = error.name.to_byte_string();
            },
            [&](ConsoleTrace const& trace) {
                entry.level = "trace";
                entry.is_error = false;
                entry.text = trace.label.is_empty() ? ByteString { "console.trace" } : trace.label.to_byte_string();
            },
            [&](ConsoleGroupEnd const&) {
                entry.level = "groupEnd";
                entry.is_error = false;
                entry.text = {};
            });

        if (tab->console_entries.size() >= max_console_entries_per_tab)
            tab->console_entries.remove(0);
        auto error_text = entry.text;
        bool is_console_error = output.output.has<ConsoleError>();
        tab->console_entries.append(move(entry));

        if (is_console_error && tab->js_eval_in_flight && !tab->js_eval_queue.is_empty()) {
            auto req = tab->js_eval_queue.take_first();
            tab->js_eval_in_flight = false;
            if (req.on_error)
                req.on_error(error_text);
            pump_js_eval_queue(tab_id);
        }
    };

    view.on_find_in_page = [this, tab_id](size_t current_match_index, Optional<size_t> const& total_match_count) {
        if (auto* tab = find_tab(tab_id)) {
            tab->find_current_match = current_match_index;
            tab->find_total_matches = total_match_count;
        }
        if (m_active_tab_id == tab_id)
            draw_status_line();
    };

    view.on_accessibility_tree_received = [this, tab_id](u64, EncodedAccessibilityTree tree) {
        auto* tab = find_tab(tab_id);
        if (!tab)
            return;
        auto callbacks = move(tab->pending_a11y_tree_callbacks);
        for (auto& cb : callbacks) {
            if (cb)
                cb(tree);
        }
    };

    view.on_received_dom_node_html = [this, tab_id](String html) {
        auto* tab = find_tab(tab_id);
        if (!tab || tab->pending_dom_html_callbacks.is_empty())
            return;
        auto cb = tab->pending_dom_html_callbacks.take_first();
        if (cb)
            cb(move(html));
    };

    view.on_received_js_console_result = [this, tab_id](DebuggerValue result) {
        auto* tab = find_tab(tab_id);
        if (!tab || !tab->js_eval_in_flight || tab->js_eval_queue.is_empty())
            return;
        auto req = tab->js_eval_queue.take_first();
        tab->js_eval_in_flight = false;
        if (req.on_result)
            req.on_result(result);
        pump_js_eval_queue(tab_id);
    };

    view.on_new_web_view = [this](Web::HTML::ActivateTab, Web::HTML::WebViewHints, CanonicalTraversable& traversable) -> String {
        auto new_tab_id = open_tab(URL::about_blank(), true, traversable);
        if (auto* new_tab = find_tab(new_tab_id); new_tab && new_tab->view)
            return new_tab->view->handle();
        return {};
    };
}

TerminalWebView::Tab* TerminalWebView::active_tab()
{
    return find_tab(m_active_tab_id);
}

TerminalWebView::Tab const* TerminalWebView::active_tab() const
{
    for (auto const& tab : m_tabs) {
        if (tab.id == m_active_tab_id)
            return &tab;
    }
    return m_tabs.is_empty() ? nullptr : &m_tabs.first();
}

TerminalWebView::Tab* TerminalWebView::find_tab(Optional<u64> tab_id)
{
    u64 id = tab_id.value_or(m_active_tab_id);
    for (auto& tab : m_tabs) {
        if (tab.id == id)
            return &tab;
    }
    return nullptr;
}

HeadlessWebView& TerminalWebView::active_view()
{
    if (auto* tab = active_tab(); tab && tab->view)
        return *tab->view;
    return *this;
}

HeadlessWebView const& TerminalWebView::active_view() const
{
    if (auto const* tab = active_tab(); tab && tab->view)
        return *tab->view;
    return *this;
}

u64 TerminalWebView::open_tab(URL::URL const& url, bool activate, Optional<CanonicalTraversable&> traversable)
{
    auto page_size = m_pane_geometry.page_pixel_size();
    auto target_viewport = page_size.is_empty() ? viewport_size() : page_size.to_type<Web::DevicePixels>();

    auto new_view = TerminalTabWebView::create(m_theme, target_viewport, m_device_pixel_ratio, traversable);
    if (m_terminal_color_scheme.has_value())
        new_view->set_preferred_color_scheme(*m_terminal_color_scheme);

    u64 tab_id = m_next_tab_id++;
    new_view->on_presented_backing_store = [this, tab_id](i32, Gfx::IntRect damage_rect) {
        if (m_active_tab_id != tab_id)
            return;
        m_pending_damage = m_pending_damage.has_value() ? m_pending_damage->united(damage_rect) : damage_rect;
        schedule_frame_flush();
    };
    new_view->on_close = [this, tab_id] {
        close_tab(tab_id);
    };

    Tab tab;
    tab.id = tab_id;
    tab.view = new_view.ptr();
    tab.owned_view = move(new_view);
    tab.is_root_tab = false;

    auto* raw_view = tab.view;
    m_tabs.append(move(tab));
    configure_tab_callbacks(tab_id, *raw_view);

    if (!traversable.has_value())
        raw_view->load_from_browser_ui(url);

    if (activate) {
        switch_tab(tab_id);
    } else {
        draw_status_line();
        notify_session_state_changed();
    }

    return tab_id;
}

bool TerminalWebView::switch_tab(u64 tab_id)
{
    auto* target = find_tab(tab_id);
    if (!target)
        return false;

    if (m_active_tab_id == tab_id)
        return true;

    if (m_prompt_mode == PromptMode::Grab)
        exit_grab_mode();
    else if (m_prompt_mode == PromptMode::Find)
        close_find_prompt();

    m_key_is_down_in_page.fill(false);
    m_held_mouse_buttons = MouseButton::None;

    m_active_tab_id = tab_id;
    force_full_redraw();
    draw_status_line();
    notify_session_state_changed();
    return true;
}

bool TerminalWebView::close_tab(Optional<u64> tab_id)
{
    u64 target_id = tab_id.value_or(m_active_tab_id);
    Optional<size_t> index;
    for (size_t i = 0; i < m_tabs.size(); ++i) {
        if (m_tabs[i].id == target_id) {
            index = i;
            break;
        }
    }
    if (!index.has_value())
        return false;

    if (m_tabs.size() <= 1) {
        quit();
        return true;
    }

    bool closing_active = (m_active_tab_id == target_id);
    if (closing_active) {
        if (m_prompt_mode == PromptMode::Grab)
            exit_grab_mode();
        else if (m_prompt_mode == PromptMode::Find)
            close_find_prompt();
    }

    u64 next_active_id = (*index > 0) ? m_tabs[*index - 1].id : m_tabs[*index + 1].id;
    auto closing_tab = m_tabs.take(*index);

    if (closing_tab.is_root_tab) {
        m_root_tab_closed = true;
        on_title_change = nullptr;
        on_url_change = nullptr;
        on_loading_state_change = nullptr;
        on_load_finish = nullptr;
        on_console_message = nullptr;
        on_find_in_page = nullptr;
        on_accessibility_tree_received = nullptr;
        on_received_dom_node_html = nullptr;
        on_received_js_console_result = nullptr;
        on_new_web_view = nullptr;
        set_system_visibility_state(Web::HTML::VisibilityState::Hidden);
        load_from_browser_ui(URL::about_blank());
    } else if (closing_tab.owned_view) {
        closing_tab.owned_view->on_presented_backing_store = nullptr;
        closing_tab.owned_view->on_close = nullptr;
        closing_tab.owned_view->on_title_change = nullptr;
        closing_tab.owned_view->on_url_change = nullptr;
        closing_tab.owned_view->on_loading_state_change = nullptr;
        closing_tab.owned_view->on_load_finish = nullptr;
        closing_tab.owned_view->on_console_message = nullptr;
        closing_tab.owned_view->on_find_in_page = nullptr;
        closing_tab.owned_view->on_accessibility_tree_received = nullptr;
        closing_tab.owned_view->on_received_dom_node_html = nullptr;
        closing_tab.owned_view->on_received_js_console_result = nullptr;
        closing_tab.owned_view->on_new_web_view = nullptr;
        // Defer view destruction in case close_tab was invoked from inside a callback on owned_view.
        Core::deferred_invoke([view = move(closing_tab.owned_view)]() mutable {
            view = nullptr;
        });
    }

    if (closing_active) {
        m_key_is_down_in_page.fill(false);
        m_held_mouse_buttons = MouseButton::None;
        m_active_tab_id = next_active_id;
        force_full_redraw();
    }

    draw_status_line();
    notify_session_state_changed();
    return true;
}

void TerminalWebView::set_agent_controlled(bool controlled, ByteString action_label)
{
    m_agent_controlled = controlled;
    m_agent_action_label = controlled ? move(action_label) : ByteString {};
    draw_status_line();
    notify_session_state_changed();
}

void TerminalWebView::set_last_grabbed_element(GrabbedElement element)
{
    m_last_grabbed_element = move(element);
    if (m_agent_server)
        m_agent_server->write_grabbed_element();
}

ByteString const& TerminalWebView::control_socket_path() const
{
    static NeverDestroyed<ByteString> empty;
    if (m_agent_server)
        return m_agent_server->socket_path();
    return *empty;
}

void TerminalWebView::notify_session_state_changed()
{
    if (m_agent_server)
        m_agent_server->write_metadata();
}

void TerminalWebView::force_full_redraw()
{
    m_frame_needs_full_redraw = true;
    m_pending_damage.clear();
    schedule_frame_flush();
}

void TerminalWebView::request_accessibility_tree_for_tab(u64 tab_id, Function<void(EncodedAccessibilityTree const&)> callback)
{
    auto* tab = find_tab(tab_id);
    if (!tab || !tab->view)
        return;
    tab->pending_a11y_tree_callbacks.append(move(callback));
    tab->view->request_accessibility_tree();
}

void TerminalWebView::request_dom_node_html_for_tab(u64 tab_id, Web::UniqueNodeID node_id, bool inner, Function<void(String)> callback)
{
    auto* tab = find_tab(tab_id);
    if (!tab || !tab->view)
        return;
    tab->pending_dom_html_callbacks.append(move(callback));
    if (inner)
        tab->view->get_dom_node_inner_html(node_id);
    else
        tab->view->get_dom_node_outer_html(node_id);
}

u64 TerminalWebView::evaluate_js_for_tab(u64 tab_id, String const& script, Function<void(DebuggerValue const&)> on_result, Function<void(StringView)> on_error)
{
    auto* tab = find_tab(tab_id);
    if (!tab || !tab->view)
        return 0;
    u64 eval_id = tab->next_js_eval_id++;
    tab->js_eval_queue.append(PendingJsEval {
        .id = eval_id,
        .script = script,
        .on_result = move(on_result),
        .on_error = move(on_error),
    });
    pump_js_eval_queue(tab_id);
    return eval_id;
}

void TerminalWebView::cancel_js_eval_for_tab(u64 tab_id, u64 eval_id)
{
    auto* tab = find_tab(tab_id);
    if (!tab || eval_id == 0)
        return;
    for (size_t i = 0; i < tab->js_eval_queue.size(); ++i) {
        if (tab->js_eval_queue[i].id != eval_id)
            continue;
        bool was_in_flight = (i == 0 && tab->js_eval_in_flight);
        tab->js_eval_queue.remove(i);
        if (was_in_flight) {
            tab->js_eval_in_flight = false;
            pump_js_eval_queue(tab_id);
        }
        return;
    }
}

void TerminalWebView::pump_js_eval_queue(u64 tab_id)
{
    auto* tab = find_tab(tab_id);
    if (!tab || !tab->view || tab->js_eval_in_flight || tab->js_eval_queue.is_empty())
        return;
    tab->js_eval_in_flight = true;
    tab->view->js_console_input(tab->js_eval_queue.first().script);
}

void TerminalWebView::wait_for_load_for_tab(u64 tab_id, Function<void(URL::URL const&)> callback)
{
    auto* tab = find_tab(tab_id);
    if (!tab)
        return;
    tab->pending_load_waiters.append(move(callback));
}

void TerminalWebView::quit()
{
    m_agent_server = nullptr;
    if (!m_terminal_modes_entered)
        return;
    leave_terminal_modes();
    Core::EventLoop::current().quit(0);
}

void TerminalWebView::write_to_terminal(StringView text)
{
    auto bytes = text.bytes();
    while (!bytes.is_empty()) {
        auto written = Core::System::write(s_terminal_fd, bytes);
        if (written.is_error()) {
            if (written.error().code() == EINTR || written.error().code() == EAGAIN)
                continue;
            return;
        }
        bytes = bytes.slice(written.value());
    }
}

void TerminalWebView::copy_to_terminal_clipboard(StringView text)
{
    auto encoded = encode_base64(text.bytes());
    if (encoded.is_error())
        return;
    write_to_terminal(ByteString::formatted("\x1b]52;c;{}\x1b\\", encoded.value()));
}

void TerminalWebView::enter_terminal_modes()
{
    if (::tcgetattr(STDIN_FILENO, &m_original_terminal_attributes) == 0) {
        auto raw_attributes = m_original_terminal_attributes;
        cfmakeraw(&raw_attributes);
        ::tcsetattr(STDIN_FILENO, TCSANOW, &raw_attributes);
    }
    m_terminal_modes_entered = true;

    // Alternate screen, hidden cursor, mouse reports for every motion with SGR pixel coordinates, focus reports,
    // bracketed paste, color scheme notifications (2031 + query 996n), in-band resize (2048), and the keyboard
    // protocol; then ask which keyboard flags took.
    write_to_terminal(ByteString::formatted(
        "\x1b[?1049h\x1b[?25l\x1b[2J"
        "\x1b[?1003h\x1b[?1006h\x1b[?1016h\x1b[?1004h\x1b[?2004h"
        "\x1b[?2031h\x1b[?996n\x1b[?2048h"
        "\x1b[>{}u\x1b[?u",
        requested_keyboard_protocol_flags));
    if (m_pane_geometry.pixel_size.is_empty())
        write_to_terminal(query_pane_pixel_size);

    m_input_notifier = Core::Notifier::construct(STDIN_FILENO, Core::Notifier::Type::Read);
    m_input_notifier->on_activation = [this] {
        u8 buffer[64 * KiB];
        auto read = Core::System::read(STDIN_FILENO, { buffer, sizeof(buffer) });
        if (read.is_error()) {
            if (read.error().code() != EINTR && read.error().code() != EAGAIN)
                quit();
            return;
        }
        if (read.value() == 0) {
            quit();
            return;
        }
        for (auto const& input : m_input_parser.parse({ buffer, read.value() }))
            handle_input(input);
    };

    m_signal_handler_ids.append(Core::EventLoop::register_signal(SIGWINCH, [this](int) {
        m_pane_geometry = query_pane_geometry();
        if (m_pane_geometry.pixel_size.is_empty())
            write_to_terminal(query_pane_pixel_size);
        apply_pane_geometry();
    }));
    for (auto signal_number : { SIGTERM, SIGHUP }) {
        m_signal_handler_ids.append(Core::EventLoop::register_signal(signal_number, [this](int) {
            quit();
        }));
    }
}

void TerminalWebView::leave_terminal_modes()
{
    if (!m_terminal_modes_entered)
        return;
    m_terminal_modes_entered = false;

    m_input_notifier = nullptr;
    for (auto id : m_signal_handler_ids)
        Core::EventLoop::unregister_signal(id);
    m_signal_handler_ids.clear();

    write_to_terminal("\x1b[<u\x1b[?2048l\x1b[?2031l\x1b[?2004l\x1b[?1004l\x1b[?1016l\x1b[?1006l\x1b[?1003l"sv);
    write_to_terminal(delete_all_images);
    write_to_terminal("\x1b[?25h\x1b[?1049l"sv);
    ::tcsetattr(STDIN_FILENO, TCSANOW, &m_original_terminal_attributes);

    // The terminal deletes each frame's file once it reads it. Remove any it had not read yet.
    for (u64 number = m_image_data_transmissions > 4 ? m_image_data_transmissions - 4 : 0; number < m_image_data_transmissions; ++number)
        (void)Core::System::unlink(temporary_frame_path(number));
}

void TerminalWebView::apply_pane_geometry()
{
    m_drawn_status_line = {};
    m_frame_needs_full_redraw = true;
    m_displayed_image_id.clear();
    write_to_terminal(delete_all_images);
    write_to_terminal("\x1b[2J"sv);
    draw_status_line();

    auto page_pixel_size = m_pane_geometry.page_pixel_size();
    if (page_pixel_size.is_empty())
        return;
    auto target_size = page_pixel_size.to_type<Web::DevicePixels>();
    for (auto& tab : m_tabs) {
        if (!tab.view)
            continue;
        auto current_size = tab.owned_view
            ? tab.owned_view->viewport_size().to_type<int>()
            : viewport_size().to_type<int>();
        if (page_pixel_size != current_size)
            tab.view->reset_viewport_size(target_size);
    }
    schedule_frame_flush();
}

void TerminalWebView::did_accept_presented_backing_store(i32, Gfx::IntRect damage_rect)
{
    if (m_root_tab_closed || &active_view() != this)
        return;
    m_pending_damage = m_pending_damage.has_value() ? m_pending_damage->united(damage_rect) : damage_rect;
    schedule_frame_flush();
}

void TerminalWebView::schedule_frame_flush()
{
    if (m_frame_flush_scheduled)
        return;
    m_frame_flush_scheduled = true;
    Core::deferred_invoke([weak_this = make_weak_ptr<TerminalWebView>()] {
        if (!weak_this)
            return;
        weak_this->m_frame_flush_scheduled = false;
        weak_this->flush_frame();
    });
}

void TerminalWebView::flush_frame()
{
    if (!m_terminal_modes_entered)
        return;

    auto frame = active_view().backing_stores().displayed_frame();
    if (!frame.has_value() || !frame->shared_image_buffer)
        return;
    auto bitmap = frame->shared_image_buffer->bitmap_if_present();
    if (!bitmap) {
        show_notice("frames are not in CPU memory");
        return;
    }

    if (auto result = transmit_frame(*bitmap); result.is_error())
        show_notice(ByteString::formatted("cannot draw frame: {}", result.error()));
    m_pending_damage.clear();
    m_frame_needs_full_redraw = false;
}

static ErrorOr<void> convert_to_rgb(Gfx::Bitmap const& bitmap, Gfx::IntRect rect, ByteBuffer& pixels)
{
    TRY(pixels.try_resize(static_cast<size_t>(rect.width()) * rect.height() * 3));
    auto red_is_low_byte = bitmap.format() == Gfx::BitmapFormat::RGBA8888 || bitmap.format() == Gfx::BitmapFormat::RGBx8888;
    auto* out = pixels.data();
    for (int y = rect.y(); y < rect.y() + rect.height(); ++y) {
        auto const* scanline = bitmap.scanline(y);
        for (int x = rect.x(); x < rect.x() + rect.width(); ++x) {
            auto pixel = scanline[x];
            u8 low = pixel & 0xff;
            u8 middle = (pixel >> 8) & 0xff;
            u8 high = (pixel >> 16) & 0xff;
            *out++ = red_is_low_byte ? low : high;
            *out++ = middle;
            *out++ = red_is_low_byte ? high : low;
        }
    }
    return {};
}

ErrorOr<void> TerminalWebView::send_image_data(StringView keys, ReadonlyBytes pixels)
{
    StringBuilder command;
    if (m_graphics_transmission == GraphicsTransmission::TemporaryFile) {
        auto path = temporary_frame_path(m_image_data_transmissions++);
        auto file = TRY(Core::File::open(path, Core::File::OpenMode::Write | Core::File::OpenMode::Truncate, 0600));
        TRY(file->write_until_depleted(pixels));
        append_graphics_command(command, ByteString::formatted("{},t=t", keys), TRY(encode_base64(path.bytes())));
        write_to_terminal(command.string_view());
        return {};
    }

    for (size_t offset = 0; offset < pixels.size(); offset += direct_transmission_raw_chunk_size) {
        auto chunk = pixels.slice(offset, min(direct_transmission_raw_chunk_size, pixels.size() - offset));
        auto has_more_chunks = offset + direct_transmission_raw_chunk_size < pixels.size();
        auto chunk_keys = offset == 0 ? ByteString::formatted("{},m={}", keys, has_more_chunks ? 1 : 0) : ByteString::formatted("m={}", has_more_chunks ? 1 : 0);
        append_graphics_command(command, chunk_keys, TRY(encode_base64(chunk)));
        if (command.length() >= direct_transmission_flush_size || !has_more_chunks) {
            write_to_terminal(command.string_view());
            command.clear();
        }
    }
    return {};
}

ErrorOr<void> TerminalWebView::transmit_frame(Gfx::Bitmap const& bitmap)
{
    // A frame laid out for a larger pane than this one is cut to fit above the status line.
    auto size = bitmap.size();
    auto page_pixel_size = m_pane_geometry.page_pixel_size();
    if (!page_pixel_size.is_empty())
        size = { min(size.width(), page_pixel_size.width()), min(size.height(), page_pixel_size.height()) };
    if (size.is_empty())
        return {};
    Gfx::IntRect frame_rect { {}, size };

    auto shows_frame_of_this_size = !m_frame_needs_full_redraw && m_displayed_image_id.has_value() && m_displayed_image_size == size;
    auto damage_rect = m_pending_damage.value_or(Gfx::IntRect {}).intersected(frame_rect);
    if (shows_frame_of_this_size && damage_rect.is_empty())
        return {};

    // Only the damaged part of a frame is sent, as an edit of the image on display.
    if (m_sends_damaged_rectangles && shows_frame_of_this_size && damage_rect != frame_rect) {
        TRY(convert_to_rgb(bitmap, damage_rect, m_frame_pixels));
        auto keys = ByteString::formatted("a=f,r=1,i={},x={},y={},s={},v={},f=24,q=1", *m_displayed_image_id, damage_rect.x(), damage_rect.y(), damage_rect.width(), damage_rect.height());
        return send_image_data(keys, m_frame_pixels);
    }

    TRY(convert_to_rgb(bitmap, frame_rect, m_frame_pixels));
    auto image_id = m_displayed_image_id == first_image_id ? first_image_id + 1 : first_image_id;
    write_to_terminal("\x1b[1;1H"sv);
    TRY(send_image_data(ByteString::formatted("a=T,f=24,s={},v={},i={},p=1,C=1,q=1", size.width(), size.height(), image_id), m_frame_pixels));
    // The new frame is placed before the old one goes, so the pane never shows neither.
    if (m_displayed_image_id.has_value())
        write_to_terminal(ByteString::formatted("\x1b_Ga=d,d=I,i={},q=2\x1b\\", *m_displayed_image_id));

    m_displayed_image_id = image_id;
    m_displayed_image_size = size;
    return {};
}

void TerminalWebView::handle_input(TerminalInput const& input)
{
    input.visit(
        [this](TerminalMouseReport const& report) {
            handle_mouse_report(report);
        },
        [this](TerminalKeyReport const& report) {
            handle_key_report(report);
        },
        [this](TerminalPaste const& paste) {
            if (m_prompt_mode == PromptMode::Url) {
                m_prompt_text = ByteString::formatted("{}{}", m_prompt_text, paste.text);
                draw_status_line();
                return;
            }
            if (m_prompt_mode == PromptMode::Find) {
                m_prompt_text = ByteString::formatted("{}{}", m_prompt_text, paste.text);
                if (!m_prompt_text.is_empty())
                    active_view().find_in_page(Utf16String::from_utf8(m_prompt_text));
                draw_status_line();
                return;
            }
            if (m_prompt_mode == PromptMode::Grab)
                return;
            active_view().commit_text_from_input_method(Utf16String::from_utf8(paste.text));
        },
        [this](TerminalFocusChange const& focus_change) {
            active_view().set_has_system_focus(focus_change.has_focus);
        },
        [this](TerminalCommand const& command) {
            handle_command(command);
        },
        [this](TerminalGraphicsReply const& reply) {
            if (reply.text.ends_with(";OK"sv))
                return;
            if (m_graphics_transmission == GraphicsTransmission::TemporaryFile) {
                // A terminal on another machine cannot read this machine's files.
                m_graphics_transmission = GraphicsTransmission::Direct;
                show_notice("sending frames inline");
                m_frame_needs_full_redraw = true;
                schedule_frame_flush();
                return;
            }
            show_notice(ByteString::formatted("graphics: {}", reply.text));
        },
        [this](TerminalKeyboardProtocolFlags const& flags) {
            m_terminal_reports_key_releases = (flags.flags & keyboard_protocol_reports_event_types) != 0;
        },
        [this](TerminalPixelSizeReport const& report) {
            if (!m_pane_geometry.pixel_size.is_empty())
                return;
            m_pane_geometry.pixel_size = report.size;
            apply_pane_geometry();
        },
        [this](TerminalInBandSizeReport const& report) {
            if (report.rows > 0)
                m_pane_geometry.rows = report.rows;
            if (report.columns > 0)
                m_pane_geometry.columns = report.columns;
            if (!report.pixel_size.is_empty())
                m_pane_geometry.pixel_size = report.pixel_size;
            apply_pane_geometry();
        },
        [this](TerminalColorScheme const& scheme) {
            auto preferred = scheme.is_dark ? Web::CSS::PreferredColorScheme::Dark : Web::CSS::PreferredColorScheme::Light;
            m_terminal_color_scheme = preferred;
            for (auto& tab : m_tabs) {
                if (tab.view)
                    tab.view->set_preferred_color_scheme(preferred);
            }
        });
}

static Web::MouseEvent mouse_event(Web::MouseEvent::Type type, Gfx::IntPoint position, MouseButton button, MouseButton buttons, KeyModifier modifiers)
{
    Web::MouseEvent event {};
    event.type = type;
    event.position = position.to_type<Web::DevicePixels>();
    event.screen_position = event.position;
    event.button = button;
    event.buttons = buttons;
    event.modifiers = modifiers;
    return event;
}

void TerminalWebView::handle_mouse_report(TerminalMouseReport const& report)
{
    auto& view = active_view();
    auto viewport = active_page_pixel_size();
    auto is_in_status_line = report.position.y() >= viewport.height();
    auto position_in_page = Gfx::IntPoint {
        clamp(report.position.x(), 0, max(0, viewport.width() - 1)),
        clamp(report.position.y(), 0, max(0, viewport.height() - 1)),
    };

    if (m_prompt_mode == PromptMode::Grab) {
        switch (report.kind) {
        case TerminalMouseReport::Kind::Motion:
            if (!is_in_status_line)
                view.node_picker_hover(position_in_page.to_type<Web::DevicePixels>());
            return;
        case TerminalMouseReport::Kind::Press:
            if (report.button == MouseButton::Secondary) {
                exit_grab_mode();
                return;
            }
            if (report.button == MouseButton::Primary && !is_in_status_line) {
                view.node_picker_pick(position_in_page.to_type<Web::DevicePixels>());
                return;
            }
            return;
        case TerminalMouseReport::Kind::Release:
        case TerminalMouseReport::Kind::Wheel:
            return;
        }
    }

    switch (report.kind) {
    case TerminalMouseReport::Kind::Wheel: {
        if (is_in_status_line)
            return;
        auto event = mouse_event(Web::MouseEvent::Type::MouseWheel, position_in_page, MouseButton::None, m_held_mouse_buttons, report.modifiers);
        event.wheel_delta_x = report.wheel_steps.x() * wheel_pixels_per_terminal_wheel_report;
        event.wheel_delta_y = report.wheel_steps.y() * wheel_pixels_per_terminal_wheel_report;
        event.wheel_tick_120ths_x = Web::wheel_tick_120ths_from_pixel_delta(event.wheel_delta_x, Web::WheelDeltaPrecision::Discrete);
        event.wheel_tick_120ths_y = Web::wheel_tick_120ths_from_pixel_delta(event.wheel_delta_y, Web::WheelDeltaPrecision::Discrete);
        event.wheel_delta_precision = Web::WheelDeltaPrecision::Discrete;
        view.enqueue_input_event(move(event));
        return;
    }

    case TerminalMouseReport::Kind::Motion:
        // A drag that leaves the page keeps going at its edge.
        if (is_in_status_line && m_held_mouse_buttons == MouseButton::None)
            return;
        view.enqueue_input_event(mouse_event(Web::MouseEvent::Type::MouseMove, position_in_page, MouseButton::None, m_held_mouse_buttons, report.modifiers));
        return;

    case TerminalMouseReport::Kind::Release: {
        if (!has_flag(m_held_mouse_buttons, report.button))
            return;
        m_held_mouse_buttons &= ~report.button;
        auto event = mouse_event(Web::MouseEvent::Type::MouseUp, position_in_page, report.button, m_held_mouse_buttons, report.modifiers);
        event.click_count = m_click_count;
        view.enqueue_input_event(move(event));
        return;
    }

    case TerminalMouseReport::Kind::Press: {
        if (is_in_status_line) {
            open_url_prompt();
            return;
        }

        auto now = MonotonicTime::now();
        auto distance = max(abs(position_in_page.x() - m_last_press_position.x()), abs(position_in_page.y() - m_last_press_position.y()));
        if (report.button == m_last_pressed_mouse_button && now - m_last_press_time < double_click_interval && distance <= double_click_distance_in_device_pixels * m_device_pixel_ratio)
            ++m_click_count;
        else
            m_click_count = 1;
        m_last_pressed_mouse_button = report.button;
        m_last_press_position = position_in_page;
        m_last_press_time = now;

        m_held_mouse_buttons |= report.button;
        auto event = mouse_event(Web::MouseEvent::Type::MouseDown, position_in_page, report.button, m_held_mouse_buttons, report.modifiers);
        event.click_count = m_click_count;
        view.enqueue_input_event(move(event));
        return;
    }
    }
}

static bool is_typed_character(u32 code_point)
{
    return code_point >= ' ' && code_point != 0x7f;
}

static bool has_shortcut_modifier(KeyModifier modifiers)
{
    return (modifiers & (KeyModifier::Mod_Ctrl | KeyModifier::Mod_Super)) != 0;
}

// The code point a key event carries, as the Qt UI takes it from the text a key types.
static u32 code_point_for_key_event(TerminalKeyReport const& report)
{
    if (!report.text_code_points.is_empty())
        return report.text_code_points.first();
    if (has_flag(report.modifiers, KeyModifier::Mod_Shift) && is_typed_character(report.code_point))
        return report.shifted_code_point.value_or(to_ascii_uppercase(report.code_point));
    return report.code_point;
}

bool TerminalWebView::handle_browser_shortcut(TerminalKeyReport const& report)
{
    auto is_key_with = [&](KeyCode key, KeyModifier modifiers) {
        return report.key == key && report.modifiers == modifiers;
    };

    if (is_key_with(KeyCode::Key_Q, KeyModifier::Mod_Ctrl)) {
        quit();
        return true;
    }
    if (is_key_with(KeyCode::Key_L, KeyModifier::Mod_Ctrl)) {
        open_url_prompt();
        return true;
    }
    if (is_key_with(KeyCode::Key_R, KeyModifier::Mod_Ctrl) || is_key_with(KeyCode::Key_F5, KeyModifier::Mod_None)) {
        active_view().reload();
        return true;
    }
    // Terminals that follow the macOS convention send Option+Left and Option+Right as Alt+B and Alt+F, the keys that
    // move a shell's cursor by words.
    if (is_key_with(KeyCode::Key_Left, KeyModifier::Mod_Alt) || is_key_with(KeyCode::Key_B, KeyModifier::Mod_Alt)) {
        active_view().traverse_the_history_by_delta(-1);
        return true;
    }
    if (is_key_with(KeyCode::Key_Right, KeyModifier::Mod_Alt) || is_key_with(KeyCode::Key_F, KeyModifier::Mod_Alt)) {
        active_view().traverse_the_history_by_delta(1);
        return true;
    }

    // Multi-tab shortcuts.
    if (is_key_with(KeyCode::Key_T, KeyModifier::Mod_Ctrl)) {
        open_tab(URL::about_blank(), true);
        open_url_prompt();
        return true;
    }
    if (is_key_with(KeyCode::Key_W, KeyModifier::Mod_Ctrl)) {
        close_tab();
        return true;
    }
    if (report.modifiers == KeyModifier::Mod_Alt && report.key >= KeyCode::Key_1 && report.key <= KeyCode::Key_9) {
        size_t index = static_cast<size_t>(to_underlying(report.key) - to_underlying(KeyCode::Key_1));
        if (index < m_tabs.size())
            switch_tab(m_tabs[index].id);
        return true;
    }
    if (is_key_with(KeyCode::Key_PageUp, KeyModifier::Mod_Ctrl) && m_tabs.size() > 1) {
        for (size_t i = 0; i < m_tabs.size(); ++i) {
            if (m_tabs[i].id == m_active_tab_id) {
                size_t prev = (i == 0) ? (m_tabs.size() - 1) : (i - 1);
                switch_tab(m_tabs[prev].id);
                break;
            }
        }
        return true;
    }
    if (is_key_with(KeyCode::Key_PageDown, KeyModifier::Mod_Ctrl) && m_tabs.size() > 1) {
        for (size_t i = 0; i < m_tabs.size(); ++i) {
            if (m_tabs[i].id == m_active_tab_id) {
                size_t next = (i + 1) % m_tabs.size();
                switch_tab(m_tabs[next].id);
                break;
            }
        }
        return true;
    }

    // Interactive Find-in-Page.
    if (is_key_with(KeyCode::Key_F, KeyModifier::Mod_Ctrl)) {
        open_find_prompt();
        return true;
    }

    // Zoom shortcuts.
    if (is_key_with(KeyCode::Key_Equal, KeyModifier::Mod_Ctrl) || is_key_with(KeyCode::Key_Plus, KeyModifier::Mod_Ctrl)
        || is_key_with(KeyCode::Key_Plus, KeyModifier::Mod_Ctrl | KeyModifier::Mod_Shift)) {
        active_view().zoom_in();
        show_notice(ByteString::formatted("zoom {}%", static_cast<int>(round(active_view().zoom_level() * 100.0))));
        notify_session_state_changed();
        return true;
    }
    if (is_key_with(KeyCode::Key_Minus, KeyModifier::Mod_Ctrl)) {
        active_view().zoom_out();
        show_notice(ByteString::formatted("zoom {}%", static_cast<int>(round(active_view().zoom_level() * 100.0))));
        notify_session_state_changed();
        return true;
    }
    if (is_key_with(KeyCode::Key_0, KeyModifier::Mod_Ctrl)) {
        active_view().reset_zoom();
        show_notice("zoom 100%");
        notify_session_state_changed();
        return true;
    }

    // Interactive Element Grab.
    if (is_key_with(KeyCode::Key_G, KeyModifier::Mod_Ctrl)) {
        enter_grab_mode();
        return true;
    }

    return false;
}

void TerminalWebView::handle_url_prompt_key(TerminalKeyReport const& report)
{
    if (report.phase == TerminalKeyReport::Phase::Release)
        return;

    switch (report.key) {
    case KeyCode::Key_Escape:
        m_prompt_mode = PromptMode::None;
        m_prompt_text = {};
        break;
    case KeyCode::Key_Return: {
        auto url_text = move(m_prompt_text);
        m_prompt_mode = PromptMode::None;
        m_prompt_text = {};
        open_url(url_text);
        break;
    }
    case KeyCode::Key_Backspace: {
        Utf8View text { m_prompt_text.view() };
        if (!text.is_empty())
            m_prompt_text = ByteString { text.unicode_substring_view(0, text.length() - 1).as_string() };
        break;
    }
    default: {
        auto code_point = code_point_for_key_event(report);
        if (has_shortcut_modifier(report.modifiers) || !is_typed_character(code_point))
            break;
        StringBuilder builder;
        builder.append(m_prompt_text);
        builder.append_code_point(code_point);
        m_prompt_text = builder.to_byte_string();
        break;
    }
    }
    draw_status_line();
}

void TerminalWebView::handle_find_prompt_key(TerminalKeyReport const& report)
{
    if (report.phase == TerminalKeyReport::Phase::Release)
        return;

    switch (report.key) {
    case KeyCode::Key_Escape:
        close_find_prompt();
        return;
    case KeyCode::Key_Return:
        if (!m_prompt_text.is_empty()) {
            if (has_flag(report.modifiers, KeyModifier::Mod_Shift))
                active_view().find_in_page_previous_match();
            else
                active_view().find_in_page_next_match();
        }
        break;
    case KeyCode::Key_Backspace: {
        Utf8View text { m_prompt_text.view() };
        if (!text.is_empty()) {
            m_prompt_text = ByteString { text.unicode_substring_view(0, text.length() - 1).as_string() };
            if (m_prompt_text.is_empty()) {
                active_view().find_in_page_end();
                if (auto* tab = active_tab()) {
                    tab->find_current_match = 0;
                    tab->find_total_matches.clear();
                }
            } else {
                active_view().find_in_page(Utf16String::from_utf8(m_prompt_text));
            }
        }
        break;
    }
    default: {
        auto code_point = code_point_for_key_event(report);
        if (has_shortcut_modifier(report.modifiers) || !is_typed_character(code_point))
            break;
        StringBuilder builder;
        builder.append(m_prompt_text);
        builder.append_code_point(code_point);
        m_prompt_text = builder.to_byte_string();
        active_view().find_in_page(Utf16String::from_utf8(m_prompt_text));
        break;
    }
    }
    draw_status_line();
}

void TerminalWebView::handle_key_report(TerminalKeyReport const& report)
{
    if (m_prompt_mode == PromptMode::Url) {
        handle_url_prompt_key(report);
        return;
    }
    if (m_prompt_mode == PromptMode::Find) {
        handle_find_prompt_key(report);
        return;
    }
    if (m_prompt_mode == PromptMode::Grab) {
        if (report.phase != TerminalKeyReport::Phase::Release
            && (report.key == KeyCode::Key_Escape || (report.key == KeyCode::Key_G && report.modifiers == KeyModifier::Mod_Ctrl))) {
            exit_grab_mode();
        }
        return;
    }

    if (report.phase != TerminalKeyReport::Phase::Release && handle_browser_shortcut(report))
        return;

    auto code_point = code_point_for_key_event(report);
    auto types_text = code_point != 0 && (!report.text_code_points.is_empty() || !has_shortcut_modifier(report.modifiers));

    auto key_event = [&](Web::KeyEvent::Type type, bool repeat) {
        Web::KeyEvent event {};
        event.type = type;
        event.key = report.key;
        event.modifiers = report.modifiers;
        event.code_point = code_point;
        event.repeat = repeat;
        event.should_insert_text = type == Web::KeyEvent::Type::KeyDown && types_text;
        return event;
    };

    // A release goes to the page only after its press did, which a shortcut, the URL prompt, or a terminal that turns
    // the press into another key keeps from it.
    auto& is_down_in_page = m_key_is_down_in_page[to_underlying(report.key)];
    auto& view = active_view();
    switch (report.phase) {
    case TerminalKeyReport::Phase::Press:
        view.enqueue_input_event(key_event(Web::KeyEvent::Type::KeyDown, false));
        if (report.is_legacy_encoding || !m_terminal_reports_key_releases)
            view.enqueue_input_event(key_event(Web::KeyEvent::Type::KeyUp, false));
        else
            is_down_in_page = true;
        break;
    case TerminalKeyReport::Phase::Repeat:
        view.enqueue_input_event(key_event(Web::KeyEvent::Type::KeyDown, true));
        break;
    case TerminalKeyReport::Phase::Release:
        if (!exchange(is_down_in_page, false))
            break;
        view.enqueue_input_event(key_event(Web::KeyEvent::Type::KeyUp, false));
        break;
    }
}

void TerminalWebView::handle_command(TerminalCommand const& command)
{
    if (command.name == "open"sv) {
        open_url(command.argument);
    } else if (command.name == "back"sv) {
        active_view().traverse_the_history_by_delta(-1);
    } else if (command.name == "forward"sv) {
        active_view().traverse_the_history_by_delta(1);
    } else if (command.name == "reload"sv) {
        active_view().reload();
    } else if (command.name == "quit"sv) {
        quit();
    } else if (command.name == "frames"sv) {
        m_sends_damaged_rectangles = command.argument == "damage"sv;
        m_frame_needs_full_redraw = true;
        schedule_frame_flush();
        show_notice(m_sends_damaged_rectangles ? "sending damaged rectangles" : "sending whole frames");
    } else {
        show_notice(ByteString::formatted("unknown command: {}", command.name));
    }
}

void TerminalWebView::open_url_prompt()
{
    if (m_prompt_mode == PromptMode::Grab)
        exit_grab_mode();
    else if (m_prompt_mode == PromptMode::Find)
        close_find_prompt();
    m_prompt_mode = PromptMode::Url;
    m_prompt_text = active_view().displayed_url().serialize().to_byte_string();
    draw_status_line();
}

void TerminalWebView::open_find_prompt()
{
    if (m_prompt_mode == PromptMode::Grab)
        exit_grab_mode();
    m_prompt_mode = PromptMode::Find;
    m_prompt_text = {};
    if (auto* tab = active_tab()) {
        tab->find_current_match = 0;
        tab->find_total_matches.clear();
    }
    draw_status_line();
}

void TerminalWebView::close_find_prompt()
{
    active_view().find_in_page_end();
    if (auto* tab = active_tab()) {
        tab->find_current_match = 0;
        tab->find_total_matches.clear();
    }
    m_prompt_mode = PromptMode::None;
    m_prompt_text = {};
    draw_status_line();
}

void TerminalWebView::enter_grab_mode()
{
    if (m_prompt_mode == PromptMode::Find)
        close_find_prompt();
    m_prompt_mode = PromptMode::Grab;
    m_prompt_text = {};

    u64 tab_id = m_active_tab_id;
    active_view().start_node_picker([this, tab_id](DevTools::DevToolsDelegate::NodePickerEvent event) {
        auto* tab = find_tab(tab_id);
        if (!tab || !tab->view)
            return;

        switch (event.type) {
        case DevTools::DevToolsDelegate::NodePickerEvent::Type::Hovered:
        case DevTools::DevToolsDelegate::NodePickerEvent::Type::Previewed:
            if (event.node_id.has_value())
                tab->view->highlight_dom_node(*event.node_id, {});
            break;
        case DevTools::DevToolsDelegate::NodePickerEvent::Type::Picked: {
            if (!event.node_id.has_value()) {
                exit_grab_mode();
                return;
            }
            auto picked_node_id = *event.node_id;
            auto page_url = tab->view->displayed_url().serialize().to_byte_string();
            auto page_title = tab->view->title().to_byte_string();
            exit_grab_mode();

            request_dom_node_html_for_tab(tab_id, picked_node_id, false, [this, tab_id, picked_node_id, page_url, page_title](String html) {
                auto outer_html = html.to_byte_string();
                auto preview = make_single_line_preview(outer_html);

                GrabbedElement element;
                element.tab_id = tab_id;
                element.node_id = picked_node_id.value();
                element.url = page_url;
                element.title = page_title;
                element.outer_html = outer_html;
                element.preview = preview;
                element.grabbed_at_ms = UnixDateTime::now().milliseconds_since_epoch();

                auto clipboard_text = ByteString::formatted("[grabbed tab={} node={} url={}] {}", tab_id, picked_node_id.value(), page_url, preview);
                set_last_grabbed_element(move(element));
                copy_to_terminal_clipboard(clipboard_text);
                show_notice(ByteString::formatted("grabbed: {}", preview));
            });
            break;
        }
        case DevTools::DevToolsDelegate::NodePickerEvent::Type::Canceled:
            exit_grab_mode();
            break;
        }
    });

    draw_status_line();
}

void TerminalWebView::exit_grab_mode()
{
    if (m_prompt_mode != PromptMode::Grab)
        return;
    active_view().stop_node_picker();
    m_prompt_mode = PromptMode::None;
    m_prompt_text = {};
    draw_status_line();
}

void TerminalWebView::open_url(StringView text, Optional<u64> tab_id)
{
    auto url = sanitize_url(text, Application::settings().search_engine_settings().engine);
    if (!url.has_value()) {
        show_notice(ByteString::formatted("not a URL: {}", text));
        return;
    }
    if (auto* tab = find_tab(tab_id); tab && tab->view)
        tab->view->load_from_browser_ui(*url);
    else
        active_view().load_from_browser_ui(*url);
}

void TerminalWebView::show_notice(ByteString notice)
{
    m_notice = move(notice);
    draw_status_line();

    if (!m_notice_timer) {
        m_notice_timer = Core::Timer::create_single_shot(AK::Duration::from_seconds(5), [this] {
            m_notice = {};
            draw_status_line();
        });
    }
    m_notice_timer->restart();
}

void TerminalWebView::draw_status_line()
{
    if (!m_terminal_modes_entered || m_pane_geometry.rows <= 0 || m_pane_geometry.columns <= 0)
        return;

    auto& view = active_view();
    size_t max_cols = static_cast<size_t>(max(0, m_pane_geometry.columns));
    size_t used_cols = 0;

    StringBuilder line;
    line.appendff("\x1b[{};1H\x1b[2K", m_pane_geometry.rows);

    auto append_styled = [&](StringView ansi_prefix, StringView content, StringView ansi_suffix = "\x1b[0m"sv) {
        if (used_cols >= max_cols || content.is_empty())
            return;
        Utf8View utf8 { content };
        size_t remaining = max_cols - used_cols;
        size_t take = min(utf8.length(), remaining);
        if (take == 0)
            return;
        auto slice = utf8.unicode_substring_view(0, take).as_string();
        if (!ansi_prefix.is_empty())
            line.append(ansi_prefix);
        line.append(slice);
        if (!ansi_suffix.is_empty())
            line.append(ansi_suffix);
        used_cols += take;
    };

    if (m_prompt_mode == PromptMode::Url) {
        auto prompt = ByteString::formatted(" Go to: {}█", m_prompt_text);
        append_styled("\x1b[1m"sv, prompt);
    } else if (m_prompt_mode == PromptMode::Find) {
        StringBuilder find_sb;
        find_sb.appendff(" Find: {}█", m_prompt_text);
        if (auto const* tab = active_tab(); tab && tab->find_total_matches.has_value()) {
            size_t total = *tab->find_total_matches;
            size_t current = total > 0 ? (tab->find_current_match + 1) : 0;
            find_sb.appendff(" [{}/{}]", current, total);
        }
        find_sb.append("  (enter next · shift-enter prev · esc close)"sv);
        append_styled("\x1b[1m"sv, find_sb.string_view());
    } else if (m_prompt_mode == PromptMode::Grab) {
        append_styled("\x1b[35;1m"sv, " [GRAB] "sv);
        append_styled("\x1b[2m"sv, "hover to highlight · click to grab element · right-click/esc cancel"sv);
    } else {
        append_styled(view.is_loading() ? "\x1b[33m"sv : "\x1b[32m"sv, "●"sv);

        if (m_agent_controlled) {
            auto badge = m_agent_action_label.is_empty()
                ? ByteString { " [AGENT]" }
                : ByteString::formatted(" [AGENT: {}]", m_agent_action_label);
            append_styled("\x1b[36;1m"sv, badge);
        }

        if (m_tabs.size() > 1) {
            append_styled(""sv, " "sv, ""sv);
            for (size_t i = 0; i < m_tabs.size() && used_cols < max_cols; ++i) {
                auto const& tab = m_tabs[i];
                auto label = tab.view && !tab.view->title().is_empty()
                    ? tab.view->title().to_byte_string()
                    : (tab.view ? tab.view->displayed_url().serialize().to_byte_string() : ByteString { "tab" });
                Utf8View label_view { label };
                if (label_view.length() > 14)
                    label = ByteString::formatted("{}…", label_view.unicode_substring_view(0, 13).as_string());
                bool is_active = (tab.id == m_active_tab_id);
                auto tab_chip = is_active
                    ? ByteString::formatted("[{}:{}]", i + 1, label)
                    : ByteString::formatted(" {}:{} ", i + 1, label);
                append_styled(is_active ? "\x1b[1;7m"sv : "\x1b[2m"sv, tab_chip);
                if (i + 1 < m_tabs.size())
                    append_styled(""sv, " "sv, ""sv);
            }
        }

        StringBuilder rest;
        auto url = view.displayed_url().serialize();
        auto heading = view.title().is_empty() ? url.to_byte_string() : view.title().to_byte_string();
        rest.appendff(" {} — {}", heading, url);
        if (abs(view.zoom_level() - 1.0) > 0.001)
            rest.appendff(" [{}%]", static_cast<int>(round(view.zoom_level() * 100.0)));
        if (!m_notice.is_empty())
            rest.appendff(" · {}", m_notice);
        rest.append("   ctrl-l url · ctrl-t tab · ctrl-f find · ctrl-g grab · ctrl-q quit"sv);
        append_styled("\x1b[2m"sv, rest.string_view());
    }

    auto status_line = line.to_byte_string();
    if (status_line == m_drawn_status_line)
        return;
    m_drawn_status_line = status_line;
    write_to_terminal(status_line);
}

}
