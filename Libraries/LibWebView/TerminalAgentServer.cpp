/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/CharacterTypes.h>
#include <AK/HashMap.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonParser.h>
#include <AK/NumericLimits.h>
#include <AK/RefCounted.h>
#include <AK/String.h>
#include <AK/StringBuilder.h>
#include <AK/Time.h>
#include <AK/Utf8View.h>
#include <LibCore/EventLoop.h>
#include <LibCore/File.h>
#include <LibCore/Promise.h>
#include <LibCore/System.h>
#include <LibFileSystem/FileSystem.h>
#include <LibWebCommon/Page/InputEvent.h>
#include <LibWebCommon/UIEvents/KeyCode.h>
#include <LibWebCommon/UIEvents/MouseButton.h>
#include <LibWebView/Application.h>
#include <LibWebView/TerminalAgentServer.h>
#include <LibWebView/TerminalWebView.h>
#include <LibWebView/URL.h>

#include <cmath>
#include <cstdlib>
#include <unistd.h>

namespace WebView {

using Web::UIEvents::KeyCode;
using Web::UIEvents::KeyModifier;
using Web::UIEvents::MouseButton;

static constexpr auto default_async_timeout = AK::Duration::from_seconds(10);
static constexpr auto default_navigation_timeout = AK::Duration::from_seconds(15);

static String json_string(StringView view)
{
    return String::from_utf8_with_replacement_character(view);
}

static String json_string(ByteString const& str)
{
    return String::from_utf8_with_replacement_character(str.view());
}

static ByteString env_or_empty(char const* name)
{
    if (char const* val = ::getenv(name))
        return val;
    return {};
}

static ErrorOr<void> write_file_atomic(ByteString const& path, ReadonlyBytes data, mode_t mode)
{
    auto tmp_path = ByteString::formatted("{}.tmp.{}", path, getpid());
    {
        auto file = TRY(Core::File::open(tmp_path, Core::File::OpenMode::Write | Core::File::OpenMode::Truncate, mode));
        TRY(file->write_until_depleted(data));
    }
    (void)Core::System::chmod(tmp_path, mode);
    TRY(Core::System::rename(tmp_path, path));
    return {};
}

static bool is_interactive_role(StringView role)
{
    return role == "button"sv
        || role == "link"sv
        || role == "textbox"sv
        || role == "searchbox"sv
        || role == "combobox"sv
        || role == "listbox"sv
        || role == "option"sv
        || role == "checkbox"sv
        || role == "radio"sv
        || role == "switch"sv
        || role == "slider"sv
        || role == "spinbutton"sv
        || role == "tab"sv
        || role == "menuitem"sv
        || role == "menuitemcheckbox"sv
        || role == "menuitemradio"sv
        || role == "treeitem"sv
        || role == "menubar"sv
        || role == "menu"sv
        || role == "summary"sv
        || role == "scrollbar"sv;
}

static bool is_structural_role(StringView role)
{
    return role == "document"sv
        || role == "rootwebarea"sv
        || role == "webarea"sv
        || role == "heading"sv
        || role == "main"sv
        || role == "navigation"sv
        || role == "banner"sv
        || role == "contentinfo"sv
        || role == "complementary"sv
        || role == "region"sv
        || role == "form"sv
        || role == "search"sv
        || role == "dialog"sv
        || role == "alertdialog"sv
        || role == "alert"sv
        || role == "status"sv
        || role == "list"sv
        || role == "listitem"sv
        || role == "table"sv
        || role == "row"sv
        || role == "cell"sv
        || role == "columnheader"sv
        || role == "rowheader"sv
        || role == "img"sv
        || role == "image"sv
        || role == "paragraph"sv
        || role == "article"sv
        || role == "section"sv
        || role == "blockquote"sv
        || role == "code"sv
        || role == "figure"sv
        || role == "tablist"sv
        || role == "tabpanel"sv
        || role == "toolbar"sv
        || role == "tree"sv
        || role == "grid"sv
        || role == "gridcell"sv;
}

static bool is_text_leaf_role(StringView role)
{
    return role == "text"sv || role == "statictext"sv || role == "StaticText"sv || role == "text leaf"sv;
}

static ByteString escape_quoted(StringView text, size_t max_len = 200)
{
    StringBuilder sb;
    size_t count = 0;
    for (auto cp : Utf8View { text }) {
        if (count >= max_len) {
            sb.append("..."sv);
            break;
        }
        if (cp == '"')
            sb.append("\\\""sv);
        else if (cp == '\\')
            sb.append("\\\\"sv);
        else if (cp == '\n' || cp == '\r' || cp == '\t')
            sb.append(' ');
        else if (cp >= ' ')
            sb.append_code_point(cp);
        ++count;
    }
    return sb.to_byte_string().trim_whitespace();
}

static ByteString strip_html_tags(StringView html)
{
    StringBuilder out;
    bool in_tag = false;
    bool prev_space = false;

    for (size_t i = 0; i < html.length(); ++i) {
        char c = html[i];
        if (c == '<') {
            in_tag = true;
            continue;
        }
        if (c == '>') {
            in_tag = false;
            if (!prev_space && !out.is_empty()) {
                out.append(' ');
                prev_space = true;
            }
            continue;
        }
        if (in_tag)
            continue;

        if (c == '&') {
            auto rest = html.substring_view(i);
            if (rest.starts_with("&amp;"sv)) {
                out.append('&');
                i += 4;
                prev_space = false;
                continue;
            }
            if (rest.starts_with("&lt;"sv)) {
                out.append('<');
                i += 3;
                prev_space = false;
                continue;
            }
            if (rest.starts_with("&gt;"sv)) {
                out.append('>');
                i += 3;
                prev_space = false;
                continue;
            }
            if (rest.starts_with("&quot;"sv)) {
                out.append('"');
                i += 5;
                prev_space = false;
                continue;
            }
            if (rest.starts_with("&#39;"sv) || rest.starts_with("&apos;"sv)) {
                out.append('\'');
                i += rest.starts_with("&#39;"sv) ? 4 : 5;
                prev_space = false;
                continue;
            }
            if (rest.starts_with("&nbsp;"sv)) {
                if (!prev_space && !out.is_empty()) {
                    out.append(' ');
                    prev_space = true;
                }
                i += 5;
                continue;
            }
        }

        if (is_ascii_space(c)) {
            if (!prev_space && !out.is_empty()) {
                out.append(' ');
                prev_space = true;
            }
        } else {
            out.append(c);
            prev_space = false;
        }
    }
    return out.to_byte_string().trim_whitespace();
}

static JsonValue debugger_value_to_json(DebuggerValue const& value)
{
    switch (value.type) {
    case DebuggerValueType::Undefined:
    case DebuggerValueType::Uninitialized:
    case DebuggerValueType::Null:
        return JsonValue {};
    case DebuggerValueType::Boolean:
        return JsonValue { value.boolean_value };
    case DebuggerValueType::Number:
        if (std::isfinite(value.number_value))
            return JsonValue { value.number_value };
        return JsonValue { json_string(ByteString::formatted("{}", value.number_value)) };
    case DebuggerValueType::String:
        return JsonValue { json_string(value.text.to_byte_string()) };
    case DebuggerValueType::BigInt:
        return JsonValue { json_string(value.text.to_byte_string()) };
    case DebuggerValueType::Object: {
        if (!value.grip_fields.is_null())
            return value.grip_fields;
        JsonObject obj;
        obj.set("class"sv, value.object_class);
        obj.set("object_id"sv, value.object_id);
        return JsonValue { move(obj) };
    }
    }
    return JsonValue {};
}

static StringView debugger_value_type_name(DebuggerValueType type)
{
    switch (type) {
    case DebuggerValueType::Undefined:
        return "undefined"sv;
    case DebuggerValueType::Null:
        return "null"sv;
    case DebuggerValueType::Boolean:
        return "boolean"sv;
    case DebuggerValueType::Number:
        return "number"sv;
    case DebuggerValueType::String:
        return "string"sv;
    case DebuggerValueType::BigInt:
        return "bigint"sv;
    case DebuggerValueType::Object:
        return "object"sv;
    case DebuggerValueType::Uninitialized:
        return "uninitialized"sv;
    }
    return "unknown"sv;
}

static ByteString debugger_value_display(DebuggerValue const& value)
{
    switch (value.type) {
    case DebuggerValueType::Undefined:
        return "undefined";
    case DebuggerValueType::Uninitialized:
        return "<uninitialized>";
    case DebuggerValueType::Null:
        return "null";
    case DebuggerValueType::Boolean:
        return value.boolean_value ? "true" : "false";
    case DebuggerValueType::Number:
        return ByteString::formatted("{}", value.number_value);
    case DebuggerValueType::String:
        return value.text.to_byte_string();
    case DebuggerValueType::BigInt:
        return value.text.to_byte_string();
    case DebuggerValueType::Object:
        if (!value.grip_fields.is_null())
            return value.grip_fields.serialized().to_byte_string();
        if (!value.object_class.is_empty())
            return ByteString::formatted("[object {}]", value.object_class);
        return "[object Object]";
    }
    return {};
}

struct ParsedKeySpec {
    KeyCode key { KeyCode::Key_Invalid };
    KeyModifier modifiers { KeyModifier::Mod_None };
    u32 code_point { 0 };
    bool printable { false };
};

static Optional<ParsedKeySpec> parse_key_spec(StringView spec)
{
    if (spec.is_empty())
        return {};

    ParsedKeySpec result;
    Vector<StringView> parts;
    size_t start = 0;
    for (size_t i = 0; i <= spec.length(); ++i) {
        if (i == spec.length() || (spec[i] == '+' && i > start)) {
            parts.append(spec.substring_view(start, i - start));
            start = i + 1;
        }
    }
    if (parts.is_empty())
        return {};

    for (size_t i = 0; i + 1 < parts.size(); ++i) {
        auto mod = parts[i].to_byte_string().to_lowercase();
        if (mod == "control"sv || mod == "ctrl"sv)
            result.modifiers |= KeyModifier::Mod_Ctrl;
        else if (mod == "alt"sv || mod == "option"sv)
            result.modifiers |= KeyModifier::Mod_Alt;
        else if (mod == "shift"sv)
            result.modifiers |= KeyModifier::Mod_Shift;
        else if (mod == "meta"sv || mod == "super"sv || mod == "cmd"sv || mod == "command"sv)
            result.modifiers |= KeyModifier::Mod_Super;
        else
            return {};
    }

    auto key_part = parts.last();
    auto key_lower = key_part.to_byte_string().to_lowercase();

    if (key_lower == "enter"sv || key_lower == "return"sv) {
        result.key = KeyCode::Key_Return;
        result.code_point = '\r';
    } else if (key_lower == "tab"sv) {
        result.key = KeyCode::Key_Tab;
        result.code_point = '\t';
    } else if (key_lower == "escape"sv || key_lower == "esc"sv) {
        result.key = KeyCode::Key_Escape;
        result.code_point = 0x1b;
    } else if (key_lower == "backspace"sv) {
        result.key = KeyCode::Key_Backspace;
        result.code_point = 0x08;
    } else if (key_lower == "delete"sv || key_lower == "del"sv) {
        result.key = KeyCode::Key_Delete;
    } else if (key_lower == "space"sv || key_part == " "sv) {
        result.key = KeyCode::Key_Space;
        result.code_point = ' ';
        result.printable = true;
    } else if (key_lower == "arrowup"sv || key_lower == "up"sv) {
        result.key = KeyCode::Key_Up;
    } else if (key_lower == "arrowdown"sv || key_lower == "down"sv) {
        result.key = KeyCode::Key_Down;
    } else if (key_lower == "arrowleft"sv || key_lower == "left"sv) {
        result.key = KeyCode::Key_Left;
    } else if (key_lower == "arrowright"sv || key_lower == "right"sv) {
        result.key = KeyCode::Key_Right;
    } else if (key_lower == "home"sv) {
        result.key = KeyCode::Key_Home;
    } else if (key_lower == "end"sv) {
        result.key = KeyCode::Key_End;
    } else if (key_lower == "pageup"sv) {
        result.key = KeyCode::Key_PageUp;
    } else if (key_lower == "pagedown"sv) {
        result.key = KeyCode::Key_PageDown;
    } else if (key_lower == "insert"sv) {
        result.key = KeyCode::Key_Insert;
    } else if (key_lower == "f1"sv) {
        result.key = KeyCode::Key_F1;
    } else if (key_lower == "f2"sv) {
        result.key = KeyCode::Key_F2;
    } else if (key_lower == "f3"sv) {
        result.key = KeyCode::Key_F3;
    } else if (key_lower == "f4"sv) {
        result.key = KeyCode::Key_F4;
    } else if (key_lower == "f5"sv) {
        result.key = KeyCode::Key_F5;
    } else if (key_lower == "f6"sv) {
        result.key = KeyCode::Key_F6;
    } else if (key_lower == "f7"sv) {
        result.key = KeyCode::Key_F7;
    } else if (key_lower == "f8"sv) {
        result.key = KeyCode::Key_F8;
    } else if (key_lower == "f9"sv) {
        result.key = KeyCode::Key_F9;
    } else if (key_lower == "f10"sv) {
        result.key = KeyCode::Key_F10;
    } else if (key_lower == "f11"sv) {
        result.key = KeyCode::Key_F11;
    } else if (key_lower == "f12"sv) {
        result.key = KeyCode::Key_F12;
    } else {
        Utf8View utf8 { key_part };
        if (utf8.length() != 1)
            return {};
        u32 cp = *utf8.begin();
        result.code_point = cp;
        result.printable = (cp >= ' ' && cp != 0x7f);
        if (cp >= 'a' && cp <= 'z') {
            result.key = static_cast<KeyCode>(to_underlying(KeyCode::Key_A) + (cp - 'a'));
        } else if (cp >= 'A' && cp <= 'Z') {
            result.key = static_cast<KeyCode>(to_underlying(KeyCode::Key_A) + (cp - 'A'));
            result.modifiers |= KeyModifier::Mod_Shift;
        } else if (cp >= '0' && cp <= '9') {
            result.key = static_cast<KeyCode>(to_underlying(KeyCode::Key_0) + (cp - '0'));
        } else {
            switch (cp) {
            case '-':
                result.key = KeyCode::Key_Minus;
                break;
            case '=':
                result.key = KeyCode::Key_Equal;
                break;
            case '+':
                result.key = KeyCode::Key_Plus;
                break;
            case '/':
                result.key = KeyCode::Key_Slash;
                break;
            case '.':
                result.key = KeyCode::Key_Period;
                break;
            case ',':
                result.key = KeyCode::Key_Comma;
                break;
            case ';':
                result.key = KeyCode::Key_Semicolon;
                break;
            case ':':
                result.key = KeyCode::Key_Colon;
                break;
            case '[':
                result.key = KeyCode::Key_LeftBracket;
                break;
            case ']':
                result.key = KeyCode::Key_RightBracket;
                break;
            case '\\':
                result.key = KeyCode::Key_Backslash;
                break;
            case '\'':
                result.key = KeyCode::Key_Apostrophe;
                break;
            case '"':
                result.key = KeyCode::Key_DoubleQuote;
                break;
            case '`':
                result.key = KeyCode::Key_Backtick;
                break;
            default:
                result.key = KeyCode::Key_Invalid;
                break;
            }
        }
    }

    return result;
}

static void dispatch_key_press(HeadlessWebView& view, ParsedKeySpec const& spec)
{
    bool has_shortcut = (spec.modifiers & (KeyModifier::Mod_Ctrl | KeyModifier::Mod_Super | KeyModifier::Mod_Alt)) != 0;
    Web::KeyEvent down {};
    down.type = Web::KeyEvent::Type::KeyDown;
    down.key = spec.key;
    down.modifiers = spec.modifiers;
    down.code_point = spec.code_point;
    down.should_insert_text = spec.printable && !has_shortcut;
    view.enqueue_input_event(move(down));

    Web::KeyEvent up {};
    up.type = Web::KeyEvent::Type::KeyUp;
    up.key = spec.key;
    up.modifiers = spec.modifiers;
    up.code_point = spec.code_point;
    up.should_insert_text = false;
    view.enqueue_input_event(move(up));
}

static Optional<u64> extract_tab_id(JsonObject const& params)
{
    if (auto val = params.get("tab"sv); val.has_value()) {
        if (auto id = val->get_u64(); id.has_value())
            return *id;
    }
    return {};
}

static TerminalWebView::AccessibilityRef const* find_ref(TerminalWebView::Tab const& tab, StringView ref_input)
{
    auto normalized = ref_input.starts_with('@') ? ref_input.substring_view(1) : ref_input;
    for (auto const& entry : tab.accessibility_refs) {
        if (entry.ref == normalized)
            return &entry;
    }
    return nullptr;
}

bool TerminalAgentServer::is_native_text_control_outer_html(StringView outer_html)
{
    auto trimmed = outer_html.trim_whitespace();
    if (!trimmed.starts_with('<'))
        return false;
    auto rest = trimmed.substring_view(1);
    auto matches_tag = [&](StringView tag) {
        if (rest.length() < tag.length())
            return false;
        if (!rest.substring_view(0, tag.length()).equals_ignoring_ascii_case(tag))
            return false;
        if (rest.length() == tag.length())
            return true;
        char next = rest[tag.length()];
        return next == '>' || next == '/' || is_ascii_space(next);
    };
    return matches_tag("input"sv) || matches_tag("textarea"sv);
}

TerminalAgentServer::AccessibilitySnapshotResult TerminalAgentServer::build_accessibility_snapshot(ReadonlySpan<AccessibilityNodeData> nodes, bool interactive_only, Optional<int> max_depth)
{
    AccessibilitySnapshotResult result;
    if (nodes.is_empty())
        return result;

    HashMap<i64, size_t> id_to_index;
    for (size_t i = 0; i < nodes.size(); ++i)
        id_to_index.set(nodes[i].id, i);

    Vector<size_t> root_indices;
    for (size_t i = 0; i < nodes.size(); ++i) {
        if (nodes[i].parent_id < 0 || !id_to_index.contains(nodes[i].parent_id))
            root_indices.append(i);
    }
    if (root_indices.is_empty())
        root_indices.append(0);

    StringBuilder tree;
    size_t next_ref_number = 1;
    Vector<i64> ancestor_stack;

    Function<void(size_t, int)> visit = [&](size_t idx, int depth) {
        if (max_depth.has_value() && depth > *max_depth)
            return;

        auto const& node = nodes[idx];
        auto role_raw = MUST(node.role.view().to_utf8());
        auto role_lower = role_raw.to_byte_string().to_lowercase();
        auto name_clean = escape_quoted(node.name.bytes_as_string_view());
        auto value_clean = escape_quoted(node.details->value.bytes_as_string_view());
        auto url_clean = escape_quoted(node.details->url.bytes_as_string_view(), 240);
        auto desc_clean = escape_quoted(node.details->description.bytes_as_string_view(), 160);

        bool interactive = is_interactive_role(role_lower) || node.is_editable;
        bool text_leaf = is_text_leaf_role(role_lower);
        bool structural = is_structural_role(role_lower);

        bool emit = false;
        if (interactive_only) {
            emit = interactive && node.id > 0;
        } else if (interactive) {
            emit = true;
        } else if (text_leaf) {
            emit = !name_clean.is_empty();
        } else if (structural) {
            emit = !name_clean.is_empty() || !value_clean.is_empty() || !node.child_ids.is_empty();
        } else {
            emit = !name_clean.is_empty() || !value_clean.is_empty();
        }

        int child_depth = depth;
        if (emit) {
            bool assign_ref = node.id > 0 && (interactive || (!interactive_only && !text_leaf && !name_clean.is_empty() && role_lower != "document"sv && role_lower != "rootwebarea"sv && role_lower != "webarea"sv));
            ByteString ref_label;
            if (assign_ref) {
                ref_label = ByteString::formatted("e{}", next_ref_number++);
                TerminalWebView::AccessibilityRef ref_entry;
                ref_entry.ref = ref_label;
                ref_entry.node_id = node.id;
                ref_entry.ancestor_node_ids = ancestor_stack;
                ref_entry.role = role_lower;
                ref_entry.name = node.name.to_byte_string();
                ref_entry.value = node.details->value.to_byte_string();
                ref_entry.url = node.details->url.to_byte_string();
                ref_entry.bounds = node.bounds;
                ref_entry.is_editable = node.is_editable;
                ref_entry.is_disabled = node.is_disabled;
                ref_entry.is_focused = node.is_focused;
                ref_entry.is_selected = node.is_selected;
                result.refs.append(move(ref_entry));
            }

            int indent = interactive_only ? 0 : depth;
            for (int i = 0; i < indent; ++i)
                tree.append("  "sv);
            tree.append("- "sv);
            tree.append(role_lower.is_empty() ? "generic"sv : role_lower.view());

            if (!name_clean.is_empty())
                tree.appendff(" \"{}\"", name_clean);
            if (!ref_label.is_empty())
                tree.appendff(" [ref={}]", ref_label);
            if (node.heading_level > 0)
                tree.appendff(" [level={}]", node.heading_level);
            if (node.is_focused)
                tree.append(" [focused]"sv);
            if (node.is_disabled)
                tree.append(" [disabled]"sv);
            if (node.is_selected)
                tree.append(" [selected]"sv);
            if (node.is_required)
                tree.append(" [required]"sv);
            if (node.is_read_only)
                tree.append(" [readonly]"sv);
            if (node.checked_state == AccessibilityNodeData::CheckedState::Checked)
                tree.append(" [checked]"sv);
            else if (node.checked_state == AccessibilityNodeData::CheckedState::Mixed)
                tree.append(" [checked=mixed]"sv);
            if (node.expanded_state == AccessibilityNodeData::ExpandedState::Expanded)
                tree.append(" [expanded]"sv);
            else if (node.expanded_state == AccessibilityNodeData::ExpandedState::Collapsed)
                tree.append(" [collapsed]"sv);
            if (node.pressed_state == AccessibilityNodeData::PressedState::Pressed)
                tree.append(" [pressed]"sv);
            if (!value_clean.is_empty() && value_clean != name_clean)
                tree.appendff(" value=\"{}\"", value_clean);
            if (!url_clean.is_empty())
                tree.appendff(" url=\"{}\"", url_clean);
            if (!desc_clean.is_empty() && desc_clean != name_clean)
                tree.appendff(" desc=\"{}\"", desc_clean);
            tree.append('\n');

            child_depth = depth + 1;
        }

        if (node.id > 0)
            ancestor_stack.append(node.id);
        for (auto child_id : node.child_ids) {
            if (auto child_idx = id_to_index.get(child_id); child_idx.has_value())
                visit(*child_idx, child_depth);
        }
        if (node.id > 0)
            ancestor_stack.take_last();
    };

    for (auto root_idx : root_indices)
        visit(root_idx, 0);

    result.tree = tree.to_byte_string();
    return result;
}

ErrorOr<NonnullOwnPtr<TerminalAgentServer>> TerminalAgentServer::create(TerminalWebView& view, Optional<ByteString> socket_path)
{
    auto dir_res = Core::System::mkdir(session_directory, 0700);
    if (dir_res.is_error() && dir_res.error().code() != EEXIST)
        return dir_res.release_error();
    (void)Core::System::chmod(session_directory, 0700);

    pid_t pid = getpid();
    ByteString resolved_socket;
    if (socket_path.has_value() && !socket_path->is_empty()) {
        resolved_socket = *socket_path;
    } else if (auto env_sock = env_or_empty("LADYBIRD_TERMINAL_SOCKET"); !env_sock.is_empty()) {
        resolved_socket = move(env_sock);
    } else {
        resolved_socket = ByteString::formatted("{}/session-{}.sock", session_directory, pid);
    }

    auto metadata_path = ByteString::formatted("{}/session-{}.json", session_directory, pid);
    auto server = adopt_own(*new TerminalAgentServer(view, move(resolved_socket), move(metadata_path)));
    TRY(server->start());
    return server;
}

TerminalAgentServer::TerminalAgentServer(TerminalWebView& view, ByteString socket_path, ByteString metadata_path)
    : m_view(view)
    , m_socket_path(move(socket_path))
    , m_metadata_path(move(metadata_path))
    , m_grab_path(ByteString::formatted("{}/grab-{}.json", session_directory, getpid()))
{
}

TerminalAgentServer::~TerminalAgentServer()
{
    for (auto& timer : m_active_timers) {
        if (timer)
            timer->stop();
    }
    m_active_timers.clear();
    m_clients.clear();
    m_server = nullptr;

    (void)Core::System::unlink(m_socket_path);
    (void)Core::System::unlink(m_metadata_path);
    (void)Core::System::unlink(m_grab_path);
}

ErrorOr<void> TerminalAgentServer::start()
{
    (void)Core::System::unlink(m_socket_path);

    m_server = Core::LocalServer::construct();
    if (!m_server->listen(m_socket_path))
        return Error::from_string_literal("Failed to listen on terminal control socket");

    (void)Core::System::chmod(m_socket_path, 0600);

    m_server->on_accept = [this](NonnullOwnPtr<Core::LocalSocket> client_socket) {
        accept_client(move(client_socket));
    };

    write_metadata();
    return {};
}

void TerminalAgentServer::write_metadata()
{
    JsonObject meta;
    meta.set("pid"sv, static_cast<i64>(getpid()));
    meta.set("socket"sv, json_string(m_socket_path));
    meta.set("tty"sv, json_string(m_view.tty_path()));
    meta.set("rex_block"sv, json_string(env_or_empty("REX_BLOCK")));
    meta.set("rex_session"sv, json_string(env_or_empty("REX_SESSION")));
    meta.set("tmux_pane"sv, json_string(env_or_empty("TMUX_PANE")));
    if (auto cwd = Core::System::getcwd(); !cwd.is_error())
        meta.set("cwd"sv, json_string(cwd.value()));
    else
        meta.set("cwd"sv, String {});

    auto const* active = m_view.active_tab();
    meta.set("active_tab_id"sv, active ? active->id : 0);
    meta.set("agent_controlled"sv, m_view.is_agent_controlled());

    JsonArray tabs_json;
    for (auto const& tab : m_view.tabs()) {
        JsonObject t;
        t.set("id"sv, tab.id);
        t.set("active"sv, active && tab.id == active->id);
        if (tab.view) {
            t.set("title"sv, json_string(tab.view->title().to_byte_string()));
            t.set("url"sv, json_string(tab.view->displayed_url().serialize().to_byte_string()));
            t.set("loading"sv, tab.view->is_loading());
            t.set("zoom"sv, tab.view->zoom_level());
            t.set("can_go_back"sv, !tab.view->session_history_traversal_items(-1).is_empty());
            t.set("can_go_forward"sv, !tab.view->session_history_traversal_items(1).is_empty());
        }
        tabs_json.must_append(move(t));
    }
    meta.set("tabs"sv, move(tabs_json));

    auto serialized = meta.serialized();
    (void)write_file_atomic(m_metadata_path, serialized.bytes(), 0600);
}

void TerminalAgentServer::write_grabbed_element()
{
    auto const& grabbed = m_view.last_grabbed_element();
    if (!grabbed.has_value())
        return;

    JsonObject obj;
    obj.set("tab_id"sv, grabbed->tab_id);
    obj.set("node_id"sv, grabbed->node_id);
    obj.set("url"sv, json_string(grabbed->url));
    obj.set("title"sv, json_string(grabbed->title));
    obj.set("outer_html"sv, json_string(grabbed->outer_html));
    obj.set("preview"sv, json_string(grabbed->preview));
    obj.set("grabbed_at_ms"sv, grabbed->grabbed_at_ms);

    auto serialized = obj.serialized();
    (void)write_file_atomic(m_grab_path, serialized.bytes(), 0600);
}

void TerminalAgentServer::accept_client(NonnullOwnPtr<Core::LocalSocket> socket)
{
    (void)socket->set_blocking(false);
    u64 client_id = m_next_client_id++;
    auto conn = make<ClientConnection>(ClientConnection {
        .id = client_id,
        .socket = move(socket),
        .read_buffer = {},
        .write_buffer = {},
        .write_offset = 0,
        .write_notifier = nullptr,
        .closed = false,
    });

    if (auto fd = conn->socket->fd(); fd.has_value()) {
        conn->write_notifier = Core::Notifier::construct(*fd, Core::Notifier::Type::Write);
        conn->write_notifier->set_enabled(false);
        conn->write_notifier->on_activation = [this, client_id] {
            flush_client_writes(client_id);
        };
    }

    conn->socket->on_ready_to_read = [this, client_id] {
        handle_client_readable(client_id);
    };

    m_clients.append(move(conn));
}

TerminalAgentServer::ClientConnection* TerminalAgentServer::find_client(u64 client_id)
{
    for (auto& client : m_clients) {
        if (client->id == client_id && !client->closed)
            return client.ptr();
    }
    return nullptr;
}

void TerminalAgentServer::disconnect_client(u64 client_id)
{
    for (size_t i = 0; i < m_clients.size(); ++i) {
        if (m_clients[i]->id == client_id) {
            m_clients[i]->closed = true;
            if (m_clients[i]->write_notifier) {
                m_clients[i]->write_notifier->set_enabled(false);
                m_clients[i]->write_notifier->on_activation = nullptr;
                m_clients[i]->write_notifier->close();
            }
            m_clients[i]->socket->on_ready_to_read = nullptr;
            m_clients[i]->socket->close();
            m_clients.remove(i);
            return;
        }
    }
}

void TerminalAgentServer::handle_client_readable(u64 client_id)
{
    auto* client = find_client(client_id);
    if (!client)
        return;

    u8 chunk[16 * KiB];
    while (true) {
        auto read_res = client->socket->read_some({ chunk, sizeof(chunk) });
        if (read_res.is_error()) {
            if (read_res.error().code() == EAGAIN || read_res.error().code() == EWOULDBLOCK || read_res.error().code() == EINTR)
                break;
            disconnect_client(client_id);
            return;
        }
        auto bytes = read_res.value();
        if (bytes.is_empty()) {
            if (client->socket->is_eof()) {
                disconnect_client(client_id);
                return;
            }
            break;
        }
        (void)client->read_buffer.try_append(bytes);
    }

    // Extract newline-delimited JSON-RPC requests.
    Vector<ByteString> lines;
    while (true) {
        auto span = client->read_buffer.bytes();
        Optional<size_t> newline_pos;
        for (size_t i = 0; i < span.size(); ++i) {
            if (span[i] == '\n') {
                newline_pos = i;
                break;
            }
        }
        if (!newline_pos.has_value())
            break;

        auto line = ByteString { reinterpret_cast<char const*>(span.data()), *newline_pos }.trim_whitespace();
        size_t remaining = span.size() - (*newline_pos + 1);
        if (remaining > 0) {
            auto rest = ByteBuffer::copy(span.slice(*newline_pos + 1));
            if (!rest.is_error())
                client->read_buffer = rest.release_value();
            else
                client->read_buffer.clear();
        } else {
            client->read_buffer.clear();
        }
        if (!line.is_empty())
            lines.append(move(line));
    }

    for (auto const& line : lines) {
        if (!find_client(client_id))
            return;
        auto parsed = JsonParser::parse(line);
        if (parsed.is_error() || !parsed.value().is_object()) {
            send_error(client_id, JsonValue {}, "Invalid JSON-RPC request"sv);
            continue;
        }
        handle_request(client_id, parsed.value().as_object());
    }
}

void TerminalAgentServer::flush_client_writes(u64 client_id)
{
    auto* client = find_client(client_id);
    if (!client)
        return;

    while (client->write_offset < client->write_buffer.size()) {
        auto remaining = client->write_buffer.bytes().slice(client->write_offset);
        auto write_res = client->socket->write_some(remaining);
        if (write_res.is_error()) {
            int code = write_res.error().code();
            if (code == EINTR)
                continue;
            if (code == EAGAIN || code == EWOULDBLOCK) {
                if (client->write_notifier) {
                    client->write_notifier->set_enabled(true);
                    return;
                }
                disconnect_client(client_id);
                return;
            }
            disconnect_client(client_id);
            return;
        }
        size_t written = write_res.value();
        if (written == 0) {
            if (client->write_notifier) {
                client->write_notifier->set_enabled(true);
                return;
            }
            disconnect_client(client_id);
            return;
        }
        client->write_offset += written;
    }

    client->write_buffer.clear();
    client->write_offset = 0;
    if (client->write_notifier)
        client->write_notifier->set_enabled(false);
}

void TerminalAgentServer::send_raw_response(u64 client_id, JsonObject const& response)
{
    auto* client = find_client(client_id);
    if (!client)
        return;
    auto line = ByteString::formatted("{}\n", response.serialized());
    if (client->write_offset > 0 && client->write_offset >= 64 * KiB) {
        auto remaining = ByteBuffer::copy(client->write_buffer.bytes().slice(client->write_offset));
        if (remaining.is_error()) {
            disconnect_client(client_id);
            return;
        }
        client->write_buffer = remaining.release_value();
        client->write_offset = 0;
    }
    if (client->write_buffer.try_append(line.bytes()).is_error()) {
        disconnect_client(client_id);
        return;
    }
    flush_client_writes(client_id);
}

void TerminalAgentServer::send_ok(u64 client_id, JsonValue const& request_id, JsonValue result)
{
    JsonObject resp;
    resp.set("id"sv, request_id);
    resp.set("ok"sv, true);
    resp.set("result"sv, move(result));
    send_raw_response(client_id, resp);
}

void TerminalAgentServer::send_error(u64 client_id, JsonValue const& request_id, StringView message)
{
    JsonObject resp;
    resp.set("id"sv, request_id);
    resp.set("ok"sv, false);
    resp.set("error"sv, json_string(message));
    send_raw_response(client_id, resp);
}

JsonObject TerminalAgentServer::build_status_json() const
{
    JsonObject status;
    status.set("pid"sv, static_cast<i64>(getpid()));
    status.set("socket"sv, json_string(m_socket_path));
    status.set("tty"sv, json_string(m_view.tty_path()));
    status.set("dpr"sv, m_view.device_pixel_ratio());
    status.set("agent_controlled"sv, m_view.is_agent_controlled());
    status.set("agent_action"sv, json_string(m_view.agent_action_label()));
    status.set("has_grabbed"sv, m_view.last_grabbed_element().has_value());

    auto page_size = m_view.active_page_pixel_size();
    JsonObject vp;
    vp.set("width"sv, page_size.width());
    vp.set("height"sv, page_size.height());
    status.set("viewport"sv, move(vp));

    auto const* active = m_view.active_tab();
    status.set("active_tab_id"sv, active ? active->id : 0);
    if (active && active->view) {
        status.set("url"sv, json_string(active->view->displayed_url().serialize().to_byte_string()));
        status.set("title"sv, json_string(active->view->title().to_byte_string()));
        status.set("loading"sv, active->view->is_loading());
        status.set("zoom"sv, active->view->zoom_level());
    }

    JsonArray tabs_json;
    for (auto const& tab : m_view.tabs()) {
        JsonObject t;
        t.set("id"sv, tab.id);
        t.set("active"sv, active && tab.id == active->id);
        if (tab.view) {
            t.set("title"sv, json_string(tab.view->title().to_byte_string()));
            t.set("url"sv, json_string(tab.view->displayed_url().serialize().to_byte_string()));
            t.set("loading"sv, tab.view->is_loading());
            t.set("zoom"sv, tab.view->zoom_level());
            t.set("can_go_back"sv, !tab.view->session_history_traversal_items(-1).is_empty());
            t.set("can_go_forward"sv, !tab.view->session_history_traversal_items(1).is_empty());
        }
        tabs_json.must_append(move(t));
    }
    status.set("tabs"sv, move(tabs_json));
    return status;
}

void TerminalAgentServer::handle_request(u64 client_id, JsonObject const& request)
{
    m_active_timers.remove_all_matching([](auto const& timer) { return !timer || !timer->is_active(); });

    JsonValue request_id = request.get("id"sv).value_or(JsonValue {});
    auto method_opt = request.get_string("method"sv);
    if (!method_opt.has_value() || method_opt->is_empty()) {
        send_error(client_id, request_id, "Missing 'method' field"sv);
        return;
    }
    auto method = method_opt->bytes_as_string_view();

    JsonObject empty_params;
    JsonObject const& params = request.get_object("params"sv).value_or(empty_params);

    if (method == "status"sv) {
        send_ok(client_id, request_id, JsonValue { build_status_json() });
        return;
    }
    if (method == "done"sv) {
        m_view.set_agent_controlled(false);
        send_ok(client_id, request_id, JsonValue { build_status_json() });
        return;
    }
    if (method == "quit"sv) {
        JsonObject res;
        res.set("quitting"sv, true);
        send_ok(client_id, request_id, JsonValue { move(res) });
        Core::deferred_invoke([&view = m_view] {
            view.quit();
        });
        return;
    }
    if (method == "tabs"sv) {
        handle_tabs(client_id, move(request_id), params);
        return;
    }
    if (method == "grabbed"sv) {
        handle_grabbed(client_id, move(request_id));
        return;
    }

    // Mark agent-controlled for interactive/mutating/inspection methods.
    m_view.set_agent_controlled(true, ByteString { method });

    if (method == "snapshot"sv) {
        handle_snapshot(client_id, move(request_id), params);
    } else if (method == "eval"sv) {
        handle_eval(client_id, move(request_id), params);
    } else if (method == "click"sv) {
        handle_click(client_id, move(request_id), params);
    } else if (method == "fill"sv) {
        handle_fill(client_id, move(request_id), params);
    } else if (method == "type"sv) {
        handle_type(client_id, move(request_id), params);
    } else if (method == "press"sv) {
        handle_press(client_id, move(request_id), params);
    } else if (method == "hover"sv) {
        handle_hover(client_id, move(request_id), params);
    } else if (method == "focus"sv) {
        handle_focus(client_id, move(request_id), params);
    } else if (method == "select"sv) {
        handle_select(client_id, move(request_id), params);
    } else if (method == "scroll"sv) {
        handle_scroll(client_id, move(request_id), params);
    } else if (method == "html"sv) {
        handle_html(client_id, move(request_id), params);
    } else if (method == "text"sv) {
        handle_text(client_id, move(request_id), params);
    } else if (method == "screenshot"sv) {
        handle_screenshot(client_id, move(request_id), params);
    } else if (method == "console"sv) {
        handle_console(client_id, move(request_id), params);
    } else if (method == "navigate"sv || method == "open"sv) {
        handle_navigate(client_id, move(request_id), params);
    } else if (method == "load_html"sv) {
        handle_load_html(client_id, move(request_id), params);
    } else if (method == "back"sv || method == "forward"sv || method == "reload"sv) {
        auto* tab = m_view.find_tab(extract_tab_id(params));
        if (!tab || !tab->view) {
            send_error(client_id, request_id, "Tab not found"sv);
            return;
        }
        if (method == "back"sv)
            tab->view->traverse_the_history_by_delta(-1);
        else if (method == "forward"sv)
            tab->view->traverse_the_history_by_delta(1);
        else
            tab->view->reload();
        JsonObject res;
        res.set("tab_id"sv, tab->id);
        res.set("action"sv, json_string(method));
        send_ok(client_id, request_id, JsonValue { move(res) });
    } else if (method == "wait"sv) {
        handle_wait(client_id, move(request_id), params);
    } else if (method == "new_tab"sv) {
        handle_new_tab(client_id, move(request_id), params);
    } else if (method == "switch_tab"sv) {
        handle_switch_tab(client_id, move(request_id), params);
    } else if (method == "close_tab"sv) {
        handle_close_tab(client_id, move(request_id), params);
    } else if (method == "find"sv) {
        handle_find(client_id, move(request_id), params);
    } else if (method == "zoom"sv) {
        handle_zoom(client_id, move(request_id), params);
    } else if (method == "highlight"sv) {
        handle_highlight(client_id, move(request_id), params);
    } else {
        send_error(client_id, request_id, ByteString::formatted("Unknown method: {}", method));
    }
}

namespace {
struct AsyncGuard : public RefCounted<AsyncGuard> {
    bool answered { false };
    u64 eval_id { 0 };
    RefPtr<Core::Timer> timer;
};
}

void TerminalAgentServer::handle_snapshot(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    u64 tab_id = tab->id;
    bool interactive_only = params.get_bool("interactive"sv).value_or(false);
    Optional<int> max_depth;
    if (auto md = params.get("max_depth"sv); md.has_value()) {
        if (auto i = md->get_i32(); i.has_value())
            max_depth = *i;
    }

    auto guard = make_ref_counted<AsyncGuard>();
    guard->timer = Core::Timer::create_single_shot(default_async_timeout, [this, guard, client_id, request_id]() {
        if (exchange(guard->answered, true))
            return;
        send_error(client_id, request_id, "Timed out waiting for accessibility tree"sv);
    });
    m_active_timers.append(guard->timer);
    guard->timer->start();

    m_view.request_accessibility_tree_for_tab(tab_id, [this, guard, client_id, request_id = move(request_id), tab_id, interactive_only, max_depth](EncodedAccessibilityTree const& encoded) {
        if (exchange(guard->answered, true))
            return;
        if (guard->timer)
            guard->timer->stop();

        auto* current_tab = m_view.find_tab(tab_id);
        if (!current_tab || !current_tab->view) {
            send_error(client_id, request_id, "Tab was closed"sv);
            return;
        }

        auto decoded = encoded.decode();
        if (decoded.is_error()) {
            send_error(client_id, request_id, ByteString::formatted("Failed to decode accessibility tree: {}", decoded.error()));
            return;
        }

        auto nodes = decoded.release_value();
        resolve_accessibility_bounds(nodes);
        auto snapshot = build_accessibility_snapshot(nodes, interactive_only, max_depth);
        current_tab->accessibility_refs = snapshot.refs;

        JsonObject res;
        res.set("tab_id"sv, tab_id);
        res.set("url"sv, json_string(current_tab->view->displayed_url().serialize().to_byte_string()));
        res.set("title"sv, json_string(current_tab->view->title().to_byte_string()));
        res.set("tree"sv, json_string(snapshot.tree));

        JsonArray refs_json;
        for (auto const& ref : snapshot.refs) {
            JsonObject r;
            r.set("ref"sv, json_string(ref.ref));
            r.set("node_id"sv, ref.node_id);
            r.set("role"sv, json_string(ref.role));
            r.set("name"sv, json_string(ref.name));
            if (!ref.value.is_empty())
                r.set("value"sv, json_string(ref.value));
            if (!ref.url.is_empty())
                r.set("url"sv, json_string(ref.url));
            JsonObject b;
            b.set("x"sv, ref.bounds.x());
            b.set("y"sv, ref.bounds.y());
            b.set("width"sv, ref.bounds.width());
            b.set("height"sv, ref.bounds.height());
            r.set("bounds"sv, move(b));
            r.set("editable"sv, ref.is_editable);
            r.set("disabled"sv, ref.is_disabled);
            r.set("focused"sv, ref.is_focused);
            r.set("selected"sv, ref.is_selected);
            refs_json.must_append(move(r));
        }
        res.set("refs"sv, move(refs_json));

        send_ok(client_id, request_id, JsonValue { move(res) });
    });
}

void TerminalAgentServer::handle_eval(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    auto script_opt = params.get_string("script"sv);
    if (!script_opt.has_value()) {
        send_error(client_id, request_id, "Missing 'script' parameter"sv);
        return;
    }

    u64 tab_id = tab->id;
    auto guard = make_ref_counted<AsyncGuard>();
    guard->timer = Core::Timer::create_single_shot(default_async_timeout, [this, guard, client_id, request_id, tab_id]() {
        if (exchange(guard->answered, true))
            return;
        m_view.cancel_js_eval_for_tab(tab_id, guard->eval_id);
        send_error(client_id, request_id, "Timed out waiting for JavaScript evaluation"sv);
    });
    m_active_timers.append(guard->timer);
    guard->timer->start();

    guard->eval_id = m_view.evaluate_js_for_tab(
        tab_id,
        *script_opt,
        [this, guard, client_id, request_id, tab_id](DebuggerValue const& value) {
            if (exchange(guard->answered, true))
                return;
            if (guard->timer)
                guard->timer->stop();

            JsonObject res;
            res.set("tab_id"sv, tab_id);
            res.set("type"sv, json_string(debugger_value_type_name(value.type)));
            res.set("value"sv, debugger_value_to_json(value));
            res.set("display"sv, json_string(debugger_value_display(value)));
            send_ok(client_id, request_id, JsonValue { move(res) });
        },
        [this, guard, client_id, request_id](StringView error_message) {
            if (exchange(guard->answered, true))
                return;
            if (guard->timer)
                guard->timer->stop();
            send_error(client_id, request_id, error_message);
        });
}

static void dispatch_mouse_click(HeadlessWebView& view, Gfx::IntPoint device_pos, MouseButton button, bool is_double)
{
    auto make_mouse = [&](Web::MouseEvent::Type type, MouseButton btn, MouseButton held, int clicks) {
        Web::MouseEvent ev {};
        ev.type = type;
        ev.position = device_pos.to_type<Web::DevicePixels>();
        ev.screen_position = ev.position;
        ev.button = btn;
        ev.buttons = held;
        ev.click_count = clicks;
        return ev;
    };

    view.enqueue_input_event(make_mouse(Web::MouseEvent::Type::MouseMove, MouseButton::None, MouseButton::None, 0));
    view.enqueue_input_event(make_mouse(Web::MouseEvent::Type::MouseDown, button, button, 1));
    view.enqueue_input_event(make_mouse(Web::MouseEvent::Type::MouseUp, button, MouseButton::None, 1));
    if (is_double) {
        view.enqueue_input_event(make_mouse(Web::MouseEvent::Type::MouseDown, button, button, 2));
        view.enqueue_input_event(make_mouse(Web::MouseEvent::Type::MouseUp, button, MouseButton::None, 2));
    }
}

void TerminalAgentServer::handle_click(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    auto button_str = params.get_string("button"sv).value_or("left"_string);
    MouseButton button = MouseButton::Primary;
    if (button_str == "right"sv)
        button = MouseButton::Secondary;
    else if (button_str == "middle"sv)
        button = MouseButton::Middle;
    bool is_double = params.get_bool("double"sv).value_or(false);
    double dpr = m_view.device_pixel_ratio();

    if (auto ref_str = params.get_string("ref"sv); ref_str.has_value() && !ref_str->is_empty()) {
        auto const* ref = find_ref(*tab, ref_str->bytes_as_string_view());
        if (!ref) {
            send_error(client_id, request_id, ByteString::formatted("Unknown ref '{}' (run snapshot first)", *ref_str));
            return;
        }

        tab->view->perform_accessibility_action(ref->node_id, "scroll_into_view"_string);
        if (button == MouseButton::Primary && !is_double) {
            tab->view->perform_accessibility_action(ref->node_id, "click"_string);
        } else {
            auto center = ref->bounds.center();
            Gfx::IntPoint dev_pos {
                static_cast<int>(round(center.x() * dpr)),
                static_cast<int>(round(center.y() * dpr)),
            };
            dispatch_mouse_click(*tab->view, dev_pos, button, is_double);
        }

        JsonObject res;
        res.set("tab_id"sv, tab->id);
        res.set("ref"sv, json_string(ref->ref));
        res.set("node_id"sv, ref->node_id);
        res.set("clicked"sv, true);
        send_ok(client_id, request_id, JsonValue { move(res) });
        return;
    }

    auto x_val = params.get_double_with_precision_loss("x"sv);
    auto y_val = params.get_double_with_precision_loss("y"sv);
    if (!x_val.has_value() || !y_val.has_value()) {
        send_error(client_id, request_id, "Provide either 'ref' or numeric 'x' and 'y'"sv);
        return;
    }

    double x = *x_val;
    double y = *y_val;
    Gfx::IntPoint dev_pos {
        static_cast<int>(round(x * dpr)),
        static_cast<int>(round(y * dpr)),
    };
    dispatch_mouse_click(*tab->view, dev_pos, button, is_double);

    JsonObject res;
    res.set("tab_id"sv, tab->id);
    res.set("x"sv, x);
    res.set("y"sv, y);
    res.set("clicked"sv, true);
    send_ok(client_id, request_id, JsonValue { move(res) });
}

void TerminalAgentServer::handle_fill(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    auto ref_str = params.get_string("ref"sv);
    auto text_opt = params.get_string("text"sv);
    if (!ref_str.has_value() || ref_str->is_empty() || !text_opt.has_value()) {
        send_error(client_id, request_id, "Missing 'ref' or 'text' parameter"sv);
        return;
    }

    auto const* ref = find_ref(*tab, ref_str->bytes_as_string_view());
    if (!ref) {
        send_error(client_id, request_id, ByteString::formatted("Unknown ref '{}' (run snapshot first)", *ref_str));
        return;
    }

    bool clear = params.get_bool("clear"sv).value_or(true);
    bool submit = params.get_bool("submit"sv).value_or(false);
    u64 tab_id = tab->id;
    i64 node_id = ref->node_id;
    ByteString ref_label = ref->ref;
    String text_value = *text_opt;

    auto finish_fill = [this](u64 client_id, JsonValue const& request_id, u64 tab_id, i64 node_id, ByteString const& ref_label, String const& text_value, bool clear, bool submit, bool use_native_text_action) {
        auto* current_tab = m_view.find_tab(tab_id);
        if (!current_tab || !current_tab->view) {
            send_error(client_id, request_id, "Tab was closed"sv);
            return;
        }

        current_tab->view->perform_accessibility_action(node_id, "scroll_into_view"_string);
        current_tab->view->perform_accessibility_action(node_id, "focus"_string);

        if (use_native_text_action) {
            if (clear) {
                if (text_value.is_empty())
                    current_tab->view->perform_accessibility_text_action(node_id, "delete_text"_string, 0, NumericLimits<i32>::max(), String {});
                else
                    current_tab->view->perform_accessibility_text_action(node_id, "insert_text"_string, 0, NumericLimits<i32>::max(), text_value);
            } else if (!text_value.is_empty()) {
                current_tab->view->perform_accessibility_text_action(node_id, "insert_text"_string, NumericLimits<i32>::max(), NumericLimits<i32>::max(), text_value);
            }
        } else {
            // Fallback for contenteditable elements (including ARIA role="textbox" editors) that are not HTMLInputElement/HTMLTextAreaElement.
            if (clear) {
                if (auto select_all = parse_key_spec("Control+a"sv); select_all.has_value())
                    dispatch_key_press(*current_tab->view, *select_all);
                if (auto bs = parse_key_spec("Backspace"sv); bs.has_value())
                    dispatch_key_press(*current_tab->view, *bs);
            }
            if (!text_value.is_empty())
                current_tab->view->commit_text_from_input_method(Utf16String::from_utf8(text_value.bytes_as_string_view()));
        }

        if (submit) {
            if (auto enter = parse_key_spec("Enter"sv); enter.has_value())
                dispatch_key_press(*current_tab->view, *enter);
        }

        JsonObject res;
        res.set("tab_id"sv, tab_id);
        res.set("ref"sv, json_string(ref_label));
        res.set("node_id"sv, node_id);
        res.set("filled"sv, true);
        send_ok(client_id, request_id, JsonValue { move(res) });
    };

    bool may_be_native_text_control = (ref->role == "textbox"sv || ref->role == "searchbox"sv || ref->role == "combobox"sv || ref->role == "spinbutton"sv);
    if (!may_be_native_text_control) {
        finish_fill(client_id, request_id, tab_id, node_id, ref_label, text_value, clear, submit, false);
        return;
    }

    // Verify whether the element is an actual HTMLInputElement / HTMLTextAreaElement rather than an ARIA role="textbox"
    // contenteditable host, since WebContent's insert_text/delete_text only acts on native form text controls.
    auto guard = make_ref_counted<AsyncGuard>();
    guard->timer = Core::Timer::create_single_shot(default_async_timeout, [guard, client_id, request_id, tab_id, node_id, ref_label, text_value, clear, submit, finish_fill]() {
        if (exchange(guard->answered, true))
            return;
        finish_fill(client_id, request_id, tab_id, node_id, ref_label, text_value, clear, submit, false);
    });
    m_active_timers.append(guard->timer);
    guard->timer->start();

    m_view.request_dom_node_html_for_tab(tab_id, Web::UniqueNodeID(node_id), false, [guard, client_id, request_id = move(request_id), tab_id, node_id, ref_label = move(ref_label), text_value = move(text_value), clear, submit, finish_fill](String outer_html) {
        if (exchange(guard->answered, true))
            return;
        if (guard->timer)
            guard->timer->stop();
        bool is_native = is_native_text_control_outer_html(outer_html.bytes_as_string_view());
        finish_fill(client_id, request_id, tab_id, node_id, ref_label, text_value, clear, submit, is_native);
    });
}

void TerminalAgentServer::handle_type(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    auto text_opt = params.get_string("text"sv);
    if (!text_opt.has_value()) {
        send_error(client_id, request_id, "Missing 'text' parameter"sv);
        return;
    }

    tab->view->commit_text_from_input_method(Utf16String::from_utf8(text_opt->bytes_as_string_view()));

    JsonObject res;
    res.set("tab_id"sv, tab->id);
    res.set("typed"sv, true);
    send_ok(client_id, request_id, JsonValue { move(res) });
}

void TerminalAgentServer::handle_press(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    auto key_opt = params.get_string("key"sv);
    if (!key_opt.has_value() || key_opt->is_empty()) {
        send_error(client_id, request_id, "Missing 'key' parameter"sv);
        return;
    }

    auto parsed = parse_key_spec(key_opt->bytes_as_string_view());
    if (!parsed.has_value()) {
        send_error(client_id, request_id, ByteString::formatted("Unsupported key spec: {}", *key_opt));
        return;
    }

    dispatch_key_press(*tab->view, *parsed);

    JsonObject res;
    res.set("tab_id"sv, tab->id);
    res.set("key"sv, *key_opt);
    res.set("pressed"sv, true);
    send_ok(client_id, request_id, JsonValue { move(res) });
}

void TerminalAgentServer::handle_hover(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    double dpr = m_view.device_pixel_ratio();
    Gfx::IntPoint dev_pos;
    if (auto ref_str = params.get_string("ref"sv); ref_str.has_value() && !ref_str->is_empty()) {
        auto const* ref = find_ref(*tab, ref_str->bytes_as_string_view());
        if (!ref) {
            send_error(client_id, request_id, ByteString::formatted("Unknown ref '{}'", *ref_str));
            return;
        }
        tab->view->perform_accessibility_action(ref->node_id, "scroll_into_view"_string);
        auto center = ref->bounds.center();
        dev_pos = { static_cast<int>(round(center.x() * dpr)), static_cast<int>(round(center.y() * dpr)) };
    } else if (auto x_val = params.get_double_with_precision_loss("x"sv), y_val = params.get_double_with_precision_loss("y"sv); x_val.has_value() && y_val.has_value()) {
        dev_pos = { static_cast<int>(round(*x_val * dpr)), static_cast<int>(round(*y_val * dpr)) };
    } else {
        send_error(client_id, request_id, "Provide either 'ref' or numeric 'x' and 'y'"sv);
        return;
    }

    Web::MouseEvent ev {};
    ev.type = Web::MouseEvent::Type::MouseMove;
    ev.position = dev_pos.to_type<Web::DevicePixels>();
    ev.screen_position = ev.position;
    tab->view->enqueue_input_event(move(ev));

    JsonObject res;
    res.set("tab_id"sv, tab->id);
    res.set("hovered"sv, true);
    send_ok(client_id, request_id, JsonValue { move(res) });
}

void TerminalAgentServer::handle_focus(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    auto ref_str = params.get_string("ref"sv);
    if (!ref_str.has_value() || ref_str->is_empty()) {
        send_error(client_id, request_id, "Missing 'ref' parameter"sv);
        return;
    }
    auto const* ref = find_ref(*tab, ref_str->bytes_as_string_view());
    if (!ref) {
        send_error(client_id, request_id, ByteString::formatted("Unknown ref '{}'", *ref_str));
        return;
    }

    tab->view->perform_accessibility_action(ref->node_id, "scroll_into_view"_string);
    tab->view->perform_accessibility_action(ref->node_id, "focus"_string);

    JsonObject res;
    res.set("tab_id"sv, tab->id);
    res.set("ref"sv, json_string(ref->ref));
    res.set("focused"sv, true);
    send_ok(client_id, request_id, JsonValue { move(res) });
}

void TerminalAgentServer::handle_select(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    auto ref_str = params.get_string("ref"sv);
    if (!ref_str.has_value() || ref_str->is_empty()) {
        send_error(client_id, request_id, "Missing 'ref' parameter"sv);
        return;
    }
    auto const* ref = find_ref(*tab, ref_str->bytes_as_string_view());
    if (!ref) {
        send_error(client_id, request_id, ByteString::formatted("Unknown ref '{}'", *ref_str));
        return;
    }

    i64 target_node_id = ref->node_id;
    auto value_opt = params.get_string("value"sv);
    if (ref->role == "option"sv) {
        bool selected = params.get_bool("selected"sv).value_or(true);
        tab->view->perform_accessibility_text_action(target_node_id, "set_selected"_string, selected ? 1 : 0, 0, String {});
    } else if (value_opt.has_value() && !value_opt->is_empty()) {
        bool matched = false;
        for (auto const& candidate : tab->accessibility_refs) {
            if (candidate.role == "option"sv
                && candidate.ancestor_node_ids.contains_slow(target_node_id)
                && (candidate.name == value_opt->bytes_as_string_view() || candidate.value == value_opt->bytes_as_string_view())) {
                tab->view->perform_accessibility_text_action(candidate.node_id, "set_selected"_string, 1, 0, String {});
                target_node_id = candidate.node_id;
                matched = true;
                break;
            }
        }
        if (!matched) {
            send_error(client_id, request_id, ByteString::formatted("Option '{}' not found under ref '{}'", *value_opt, ref->ref));
            return;
        }
    } else {
        tab->view->perform_accessibility_text_action(target_node_id, "set_selected"_string, 1, 0, String {});
    }

    JsonObject res;
    res.set("tab_id"sv, tab->id);
    res.set("ref"sv, json_string(ref->ref));
    res.set("node_id"sv, target_node_id);
    res.set("selected"sv, true);
    send_ok(client_id, request_id, JsonValue { move(res) });
}

void TerminalAgentServer::handle_scroll(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    bool scrolled = false;
    if (auto ref_str = params.get_string("ref"sv); ref_str.has_value() && !ref_str->is_empty()) {
        auto const* ref = find_ref(*tab, ref_str->bytes_as_string_view());
        if (!ref) {
            send_error(client_id, request_id, ByteString::formatted("Unknown ref '{}'", *ref_str));
            return;
        }
        tab->view->perform_accessibility_action(ref->node_id, "scroll_into_view"_string);
        scrolled = true;
    }

    double dx = params.get_double_with_precision_loss("dx"sv).value_or(0.0);
    double dy = params.get_double_with_precision_loss("dy"sv).value_or(0.0);

    if (!scrolled && dx == 0 && dy == 0)
        dy = 300;

    if (dx != 0 || dy != 0) {
        auto vp = m_view.active_page_pixel_size();
        Gfx::IntPoint center { vp.width() / 2, vp.height() / 2 };
        Web::MouseEvent ev {};
        ev.type = Web::MouseEvent::Type::MouseWheel;
        ev.position = center.to_type<Web::DevicePixels>();
        ev.screen_position = ev.position;
        ev.wheel_delta_x = dx;
        ev.wheel_delta_y = dy;
        ev.wheel_tick_120ths_x = Web::wheel_tick_120ths_from_pixel_delta(dx, Web::WheelDeltaPrecision::Discrete);
        ev.wheel_tick_120ths_y = Web::wheel_tick_120ths_from_pixel_delta(dy, Web::WheelDeltaPrecision::Discrete);
        ev.wheel_delta_precision = Web::WheelDeltaPrecision::Discrete;
        tab->view->enqueue_input_event(move(ev));
    }

    JsonObject res;
    res.set("tab_id"sv, tab->id);
    res.set("dx"sv, dx);
    res.set("dy"sv, dy);
    res.set("scrolled"sv, true);
    send_ok(client_id, request_id, JsonValue { move(res) });
}

void TerminalAgentServer::handle_html(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    u64 tab_id = tab->id;
    bool inner = params.get_bool("inner"sv).value_or(false);

    if (auto ref_str = params.get_string("ref"sv); ref_str.has_value() && !ref_str->is_empty()) {
        auto const* ref = find_ref(*tab, ref_str->bytes_as_string_view());
        if (!ref) {
            send_error(client_id, request_id, ByteString::formatted("Unknown ref '{}'", *ref_str));
            return;
        }
        auto ref_copy = ref->ref;
        auto node_id = Web::UniqueNodeID(ref->node_id);

        auto guard = make_ref_counted<AsyncGuard>();
        guard->timer = Core::Timer::create_single_shot(default_async_timeout, [this, guard, client_id, request_id]() {
            if (exchange(guard->answered, true))
                return;
            send_error(client_id, request_id, "Timed out waiting for DOM HTML"sv);
        });
        m_active_timers.append(guard->timer);
        guard->timer->start();

        m_view.request_dom_node_html_for_tab(tab_id, node_id, inner, [this, guard, client_id, request_id = move(request_id), tab_id, ref_copy = move(ref_copy)](String html) {
            if (exchange(guard->answered, true))
                return;
            if (guard->timer)
                guard->timer->stop();

            JsonObject res;
            res.set("tab_id"sv, tab_id);
            res.set("ref"sv, json_string(ref_copy));
            res.set("html"sv, move(html));
            send_ok(client_id, request_id, JsonValue { move(res) });
        });
        return;
    }

    auto script = inner
        ? "(document.documentElement ? document.documentElement.innerHTML : '')"_string
        : "(document.documentElement ? document.documentElement.outerHTML : '')"_string;

    auto guard = make_ref_counted<AsyncGuard>();
    guard->timer = Core::Timer::create_single_shot(default_async_timeout, [this, guard, client_id, request_id, tab_id]() {
        if (exchange(guard->answered, true))
            return;
        m_view.cancel_js_eval_for_tab(tab_id, guard->eval_id);
        send_error(client_id, request_id, "Timed out waiting for page HTML"sv);
    });
    m_active_timers.append(guard->timer);
    guard->timer->start();

    guard->eval_id = m_view.evaluate_js_for_tab(
        tab_id,
        script,
        [this, guard, client_id, request_id, tab_id](DebuggerValue const& value) {
            if (exchange(guard->answered, true))
                return;
            if (guard->timer)
                guard->timer->stop();

            JsonObject res;
            res.set("tab_id"sv, tab_id);
            res.set("html"sv, json_string(value.text.to_byte_string()));
            send_ok(client_id, request_id, JsonValue { move(res) });
        },
        [this, guard, client_id, request_id](StringView err) {
            if (exchange(guard->answered, true))
                return;
            if (guard->timer)
                guard->timer->stop();
            send_error(client_id, request_id, err);
        });
}

void TerminalAgentServer::handle_text(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    u64 tab_id = tab->id;
    if (auto ref_str = params.get_string("ref"sv); ref_str.has_value() && !ref_str->is_empty()) {
        auto const* ref = find_ref(*tab, ref_str->bytes_as_string_view());
        if (!ref) {
            send_error(client_id, request_id, ByteString::formatted("Unknown ref '{}'", *ref_str));
            return;
        }
        auto ref_copy = ref->ref;
        auto fallback_text = !ref->value.is_empty() ? ref->value : ref->name;
        auto node_id = Web::UniqueNodeID(ref->node_id);

        auto guard = make_ref_counted<AsyncGuard>();
        guard->timer = Core::Timer::create_single_shot(default_async_timeout, [this, guard, client_id, request_id]() {
            if (exchange(guard->answered, true))
                return;
            send_error(client_id, request_id, "Timed out waiting for element text"sv);
        });
        m_active_timers.append(guard->timer);
        guard->timer->start();

        m_view.request_dom_node_html_for_tab(tab_id, node_id, true, [this, guard, client_id, request_id = move(request_id), tab_id, ref_copy = move(ref_copy), fallback_text = move(fallback_text)](String inner_html) {
            if (exchange(guard->answered, true))
                return;
            if (guard->timer)
                guard->timer->stop();

            auto extracted = strip_html_tags(inner_html.bytes_as_string_view());
            if (extracted.is_empty())
                extracted = fallback_text;

            JsonObject res;
            res.set("tab_id"sv, tab_id);
            res.set("ref"sv, json_string(ref_copy));
            res.set("text"sv, json_string(extracted));
            send_ok(client_id, request_id, JsonValue { move(res) });
        });
        return;
    }

    auto script = "((document.body && document.body.innerText) || (document.documentElement && document.documentElement.textContent) || '')"_string;
    auto guard = make_ref_counted<AsyncGuard>();
    guard->timer = Core::Timer::create_single_shot(default_async_timeout, [this, guard, client_id, request_id, tab_id]() {
        if (exchange(guard->answered, true))
            return;
        m_view.cancel_js_eval_for_tab(tab_id, guard->eval_id);
        send_error(client_id, request_id, "Timed out waiting for page text"sv);
    });
    m_active_timers.append(guard->timer);
    guard->timer->start();

    guard->eval_id = m_view.evaluate_js_for_tab(
        tab_id,
        script,
        [this, guard, client_id, request_id, tab_id](DebuggerValue const& value) {
            if (exchange(guard->answered, true))
                return;
            if (guard->timer)
                guard->timer->stop();

            JsonObject res;
            res.set("tab_id"sv, tab_id);
            res.set("text"sv, json_string(value.text.to_byte_string()));
            send_ok(client_id, request_id, JsonValue { move(res) });
        },
        [this, guard, client_id, request_id](StringView err) {
            if (exchange(guard->answered, true))
                return;
            if (guard->timer)
                guard->timer->stop();
            send_error(client_id, request_id, err);
        });
}

void TerminalAgentServer::handle_screenshot(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    u64 tab_id = tab->id;
    bool full = params.get_bool("full"sv).value_or(false);
    Optional<ByteString> requested_path;
    if (auto p = params.get_string("path"sv); p.has_value() && !p->is_empty())
        requested_path = p->to_byte_string();

    auto guard = make_ref_counted<AsyncGuard>();
    guard->timer = Core::Timer::create_single_shot(default_async_timeout, [this, guard, client_id, request_id]() {
        if (exchange(guard->answered, true))
            return;
        send_error(client_id, request_id, "Timed out waiting for screenshot"sv);
    });
    m_active_timers.append(guard->timer);
    guard->timer->start();

    auto promise = tab->view->take_screenshot(full ? ViewImplementation::ScreenshotType::Full : ViewImplementation::ScreenshotType::Visible);
    promise->when_resolved([this, guard, client_id, request_id, tab_id, full, requested_path](LexicalPath& saved_path) {
        if (exchange(guard->answered, true))
            return;
        if (guard->timer)
            guard->timer->stop();

        ByteString final_path = saved_path.string();
        if (requested_path.has_value() && *requested_path != final_path) {
            auto moved = FileSystem::move_file(*requested_path, final_path);
            if (moved.is_error()) {
                send_error(client_id, request_id, ByteString::formatted("Failed to move screenshot to '{}': {}", *requested_path, moved.error()));
                return;
            }
            final_path = *requested_path;
        }

        JsonObject res;
        res.set("tab_id"sv, tab_id);
        res.set("path"sv, json_string(final_path));
        res.set("full"sv, full);
        send_ok(client_id, request_id, JsonValue { move(res) });
    });
    promise->when_rejected([this, guard, client_id, request_id](Error& error) {
        if (exchange(guard->answered, true))
            return;
        if (guard->timer)
            guard->timer->stop();
        send_error(client_id, request_id, ByteString::formatted("Screenshot failed: {}", error));
    });
}

void TerminalAgentServer::handle_console(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    bool clear = params.get_bool("clear"sv).value_or(false);
    JsonArray entries;
    for (auto const& entry : tab->console_entries) {
        JsonObject e;
        e.set("timestamp_ms"sv, entry.timestamp_ms);
        e.set("level"sv, json_string(entry.level));
        e.set("text"sv, json_string(entry.text));
        e.set("is_error"sv, entry.is_error);
        entries.must_append(move(e));
    }

    if (clear)
        tab->console_entries.clear();

    JsonObject res;
    res.set("tab_id"sv, tab->id);
    res.set("entries"sv, move(entries));
    send_ok(client_id, request_id, JsonValue { move(res) });
}

void TerminalAgentServer::handle_navigate(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    auto url_str = params.get_string("url"sv);
    if (!url_str.has_value() || url_str->is_empty()) {
        send_error(client_id, request_id, "Missing 'url' parameter"sv);
        return;
    }

    auto resolved = sanitize_url(url_str->bytes_as_string_view(), Application::settings().search_engine_settings().engine);
    if (!resolved.has_value()) {
        send_error(client_id, request_id, ByteString::formatted("Invalid URL: {}", *url_str));
        return;
    }

    u64 tab_id = tab->id;
    bool wait = params.get_bool("wait"sv).value_or(false);
    if (!wait) {
        tab->view->load_from_browser_ui(*resolved);
        JsonObject res;
        res.set("tab_id"sv, tab_id);
        res.set("url"sv, json_string(resolved->serialize().to_byte_string()));
        send_ok(client_id, request_id, JsonValue { move(res) });
        return;
    }

    auto timeout = default_navigation_timeout;
    if (auto ms = params.get("timeout_ms"sv); ms.has_value()) {
        if (auto v = ms->get_i64(); v.has_value() && *v > 0)
            timeout = AK::Duration::from_milliseconds(clamp(*v, 100LL, 60000LL));
    }

    auto guard = make_ref_counted<AsyncGuard>();
    guard->timer = Core::Timer::create_single_shot(timeout, [this, guard, client_id, request_id]() {
        if (exchange(guard->answered, true))
            return;
        send_error(client_id, request_id, "Timed out waiting for navigation load"sv);
    });
    m_active_timers.append(guard->timer);
    guard->timer->start();

    m_view.wait_for_load_for_tab(tab_id, [this, guard, client_id, request_id = move(request_id), tab_id](URL::URL const& loaded_url) {
        if (exchange(guard->answered, true))
            return;
        if (guard->timer)
            guard->timer->stop();

        JsonObject res;
        res.set("tab_id"sv, tab_id);
        res.set("url"sv, json_string(loaded_url.serialize().to_byte_string()));
        if (auto* t = m_view.find_tab(tab_id); t && t->view)
            res.set("title"sv, json_string(t->view->title().to_byte_string()));
        send_ok(client_id, request_id, JsonValue { move(res) });
    });

    tab->view->load_from_browser_ui(*resolved);
}

void TerminalAgentServer::handle_load_html(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    auto html = params.get_string("html"sv);
    if (!html.has_value()) {
        send_error(client_id, request_id, "Missing 'html' parameter"sv);
        return;
    }

    u64 tab_id = tab->id;
    bool wait = params.get_bool("wait"sv).value_or(false);
    if (!wait) {
        tab->view->load_html(html->bytes_as_string_view());
        JsonObject res;
        res.set("tab_id"sv, tab_id);
        res.set("loaded"sv, true);
        send_ok(client_id, request_id, JsonValue { move(res) });
        return;
    }

    auto guard = make_ref_counted<AsyncGuard>();
    guard->timer = Core::Timer::create_single_shot(default_async_timeout, [this, guard, client_id, request_id]() {
        if (exchange(guard->answered, true))
            return;
        send_error(client_id, request_id, "Timed out waiting for HTML load"sv);
    });
    m_active_timers.append(guard->timer);
    guard->timer->start();

    m_view.wait_for_load_for_tab(tab_id, [this, guard, client_id, request_id = move(request_id), tab_id](URL::URL const& loaded_url) {
        if (exchange(guard->answered, true))
            return;
        if (guard->timer)
            guard->timer->stop();

        JsonObject res;
        res.set("tab_id"sv, tab_id);
        res.set("url"sv, json_string(loaded_url.serialize().to_byte_string()));
        res.set("loaded"sv, true);
        send_ok(client_id, request_id, JsonValue { move(res) });
    });

    tab->view->load_html(html->bytes_as_string_view());
}

void TerminalAgentServer::handle_wait(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    u64 tab_id = tab->id;
    bool wait_load = params.get_bool("load"sv).value_or(false);
    if (wait_load) {
        if (!tab->view->is_loading()) {
            JsonObject res;
            res.set("tab_id"sv, tab_id);
            res.set("url"sv, json_string(tab->view->displayed_url().serialize().to_byte_string()));
            res.set("waited"sv, false);
            send_ok(client_id, request_id, JsonValue { move(res) });
            return;
        }

        auto timeout = default_navigation_timeout;
        if (auto ms = params.get("ms"sv); ms.has_value()) {
            if (auto v = ms->get_i64(); v.has_value() && *v > 0)
                timeout = AK::Duration::from_milliseconds(clamp(*v, 100LL, 60000LL));
        }

        auto guard = make_ref_counted<AsyncGuard>();
        guard->timer = Core::Timer::create_single_shot(timeout, [this, guard, client_id, request_id]() {
            if (exchange(guard->answered, true))
                return;
            send_error(client_id, request_id, "Timed out waiting for page load"sv);
        });
        m_active_timers.append(guard->timer);
        guard->timer->start();

        m_view.wait_for_load_for_tab(tab_id, [this, guard, client_id, request_id = move(request_id), tab_id](URL::URL const& loaded_url) {
            if (exchange(guard->answered, true))
                return;
            if (guard->timer)
                guard->timer->stop();

            JsonObject res;
            res.set("tab_id"sv, tab_id);
            res.set("url"sv, json_string(loaded_url.serialize().to_byte_string()));
            res.set("waited"sv, true);
            send_ok(client_id, request_id, JsonValue { move(res) });
        });
        return;
    }

    i64 ms = 500;
    if (auto ms_val = params.get("ms"sv); ms_val.has_value()) {
        if (auto v = ms_val->get_i64(); v.has_value())
            ms = clamp(*v, 0LL, 60000LL);
    }

    auto timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(ms), [this, client_id, request_id = move(request_id), tab_id, ms]() {
        JsonObject res;
        res.set("tab_id"sv, tab_id);
        res.set("ms"sv, ms);
        send_ok(client_id, request_id, JsonValue { move(res) });
    });
    m_active_timers.append(timer);
    timer->start();
}

void TerminalAgentServer::handle_tabs(u64 client_id, JsonValue request_id, JsonObject const&)
{
    auto const* active = m_view.active_tab();
    JsonObject res;
    res.set("active_tab_id"sv, active ? active->id : 0);

    JsonArray tabs_json;
    for (auto const& tab : m_view.tabs()) {
        JsonObject t;
        t.set("id"sv, tab.id);
        t.set("active"sv, active && tab.id == active->id);
        if (tab.view) {
            t.set("title"sv, json_string(tab.view->title().to_byte_string()));
            t.set("url"sv, json_string(tab.view->displayed_url().serialize().to_byte_string()));
            t.set("loading"sv, tab.view->is_loading());
            t.set("zoom"sv, tab.view->zoom_level());
            t.set("can_go_back"sv, !tab.view->session_history_traversal_items(-1).is_empty());
            t.set("can_go_forward"sv, !tab.view->session_history_traversal_items(1).is_empty());
        }
        tabs_json.must_append(move(t));
    }
    res.set("tabs"sv, move(tabs_json));
    send_ok(client_id, request_id, JsonValue { move(res) });
}

void TerminalAgentServer::handle_new_tab(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    URL::URL target_url = URL::about_blank();
    if (auto url_str = params.get_string("url"sv); url_str.has_value() && !url_str->is_empty()) {
        auto resolved = sanitize_url(url_str->bytes_as_string_view(), Application::settings().search_engine_settings().engine);
        if (!resolved.has_value()) {
            send_error(client_id, request_id, ByteString::formatted("Invalid URL: {}", *url_str));
            return;
        }
        target_url = resolved.release_value();
    }

    bool activate = params.get_bool("activate"sv).value_or(true);
    u64 id = m_view.open_tab(target_url, activate);

    JsonObject res;
    res.set("id"sv, id);
    res.set("active"sv, activate);
    res.set("url"sv, json_string(target_url.serialize().to_byte_string()));
    send_ok(client_id, request_id, JsonValue { move(res) });
}

void TerminalAgentServer::handle_switch_tab(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto id_val = params.get("id"sv);
    if (!id_val.has_value() || !id_val->get_u64().has_value()) {
        send_error(client_id, request_id, "Missing numeric 'id' parameter"sv);
        return;
    }

    u64 id = *id_val->get_u64();
    if (!m_view.switch_tab(id)) {
        send_error(client_id, request_id, ByteString::formatted("Tab {} not found", id));
        return;
    }

    JsonObject res;
    res.set("active_tab_id"sv, id);
    send_ok(client_id, request_id, JsonValue { move(res) });
}

void TerminalAgentServer::handle_close_tab(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    Optional<u64> target_id;
    if (auto id_val = params.get("id"sv); id_val.has_value())
        target_id = id_val->get_u64();

    auto* tab = m_view.find_tab(target_id);
    if (!tab) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    u64 closing_id = tab->id;
    bool is_last = (m_view.tabs().size() <= 1);
    if (is_last) {
        JsonObject res;
        res.set("closed_tab_id"sv, closing_id);
        res.set("quitting"sv, true);
        send_ok(client_id, request_id, JsonValue { move(res) });
        Core::deferred_invoke([&view = m_view, closing_id] {
            view.close_tab(closing_id);
        });
        return;
    }

    m_view.close_tab(closing_id);
    JsonObject res;
    res.set("closed_tab_id"sv, closing_id);
    if (auto const* active = m_view.active_tab())
        res.set("active_tab_id"sv, active->id);
    send_ok(client_id, request_id, JsonValue { move(res) });
}

void TerminalAgentServer::handle_find(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    u64 tab_id = tab->id;
    if (params.get_bool("end"sv).value_or(false)) {
        tab->view->find_in_page_end();
        tab->find_current_match = 0;
        tab->find_total_matches.clear();
        JsonObject res;
        res.set("tab_id"sv, tab_id);
        res.set("ended"sv, true);
        send_ok(client_id, request_id, JsonValue { move(res) });
        return;
    }

    if (auto query = params.get_string("query"sv); query.has_value() && !query->is_empty()) {
        tab->view->find_in_page(Utf16String::from_utf8(query->bytes_as_string_view()));
    } else if (params.get_bool("next"sv).value_or(false)) {
        tab->view->find_in_page_next_match();
    } else if (params.get_bool("prev"sv).value_or(false)) {
        tab->view->find_in_page_previous_match();
    } else {
        send_error(client_id, request_id, "Provide 'query', 'next', 'prev', or 'end'"sv);
        return;
    }

    // Give WebContent a brief window to deliver on_find_in_page match counts.
    auto timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(150), [this, client_id, request_id = move(request_id), tab_id]() {
        auto* current = m_view.find_tab(tab_id);
        JsonObject res;
        res.set("tab_id"sv, tab_id);
        if (current) {
            size_t total = current->find_total_matches.value_or(0);
            res.set("current"sv, total > 0 ? (current->find_current_match + 1) : 0);
            res.set("total"sv, total);
        }
        send_ok(client_id, request_id, JsonValue { move(res) });
    });
    m_active_timers.append(timer);
    timer->start();
}

void TerminalAgentServer::handle_zoom(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    if (params.get_bool("reset"sv).value_or(false)) {
        tab->view->reset_zoom();
    } else if (auto level = params.get_double_with_precision_loss("level"sv); level.has_value()) {
        tab->view->set_zoom(*level);
    } else if (auto delta = params.get_double_with_precision_loss("delta"sv); delta.has_value()) {
        if (*delta > 0)
            tab->view->zoom_in();
        else if (*delta < 0)
            tab->view->zoom_out();
    }

    m_view.notify_session_state_changed();
    JsonObject res;
    res.set("tab_id"sv, tab->id);
    res.set("zoom"sv, tab->view->zoom_level());
    send_ok(client_id, request_id, JsonValue { move(res) });
}

void TerminalAgentServer::handle_highlight(u64 client_id, JsonValue request_id, JsonObject const& params)
{
    auto* tab = m_view.find_tab(extract_tab_id(params));
    if (!tab || !tab->view) {
        send_error(client_id, request_id, "Tab not found"sv);
        return;
    }

    if (params.get_bool("clear"sv).value_or(false)) {
        tab->view->clear_highlighted_dom_node();
        JsonObject res;
        res.set("tab_id"sv, tab->id);
        res.set("cleared"sv, true);
        send_ok(client_id, request_id, JsonValue { move(res) });
        return;
    }

    auto ref_str = params.get_string("ref"sv);
    if (!ref_str.has_value() || ref_str->is_empty()) {
        tab->view->clear_highlighted_dom_node();
        JsonObject res;
        res.set("tab_id"sv, tab->id);
        res.set("cleared"sv, true);
        send_ok(client_id, request_id, JsonValue { move(res) });
        return;
    }

    auto const* ref = find_ref(*tab, ref_str->bytes_as_string_view());
    if (!ref) {
        send_error(client_id, request_id, ByteString::formatted("Unknown ref '{}'", *ref_str));
        return;
    }

    tab->view->highlight_dom_node(Web::UniqueNodeID(ref->node_id), {});
    JsonObject res;
    res.set("tab_id"sv, tab->id);
    res.set("ref"sv, json_string(ref->ref));
    res.set("node_id"sv, ref->node_id);
    res.set("highlighted"sv, true);
    send_ok(client_id, request_id, JsonValue { move(res) });
}

void TerminalAgentServer::handle_grabbed(u64 client_id, JsonValue request_id)
{
    auto const& grabbed = m_view.last_grabbed_element();
    if (!grabbed.has_value()) {
        JsonObject res;
        res.set("grabbed"sv, JsonValue {});
        send_ok(client_id, request_id, JsonValue { move(res) });
        return;
    }

    JsonObject obj;
    obj.set("tab_id"sv, grabbed->tab_id);
    obj.set("node_id"sv, grabbed->node_id);
    obj.set("url"sv, json_string(grabbed->url));
    obj.set("title"sv, json_string(grabbed->title));
    obj.set("outer_html"sv, json_string(grabbed->outer_html));
    obj.set("preview"sv, json_string(grabbed->preview));
    obj.set("grabbed_at_ms"sv, grabbed->grabbed_at_ms);

    JsonObject res;
    res.set("grabbed"sv, move(obj));
    send_ok(client_id, request_id, JsonValue { move(res) });
}

}
