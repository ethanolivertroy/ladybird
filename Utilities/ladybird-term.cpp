/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/ByteBuffer.h>
#include <AK/ByteString.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonParser.h>
#include <AK/JsonValue.h>
#include <AK/LexicalPath.h>
#include <AK/Optional.h>
#include <AK/QuickSort.h>
#include <AK/String.h>
#include <AK/StringBuilder.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <LibCore/Directory.h>
#include <LibCore/File.h>
#include <LibCore/Socket.h>
#include <LibCore/System.h>
#include <LibFileSystem/FileSystem.h>
#include <LibMain/Main.h>

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <sys/wait.h>
#include <unistd.h>

namespace {

constexpr StringView session_directory = "/tmp/ladybird-terminal"sv;

String json_string(StringView view)
{
    return String::from_utf8_with_replacement_character(view);
}

ByteString env_or_empty(char const* name)
{
    if (char const* val = ::getenv(name))
        return val;
    return {};
}

bool is_pid_alive(pid_t pid)
{
    if (pid <= 0)
        return false;
    if (::kill(pid, 0) == 0)
        return true;
    return errno == EPERM;
}

struct SessionInfo {
    pid_t pid { 0 };
    ByteString socket_path;
    ByteString metadata_path;
    ByteString tty;
    ByteString rex_block;
    ByteString rex_session;
    ByteString tmux_pane;
    ByteString cwd;
    u64 active_tab_id { 0 };
    bool agent_controlled { false };
    JsonObject raw_json;
    time_t mtime { 0 };
};

void cleanup_stale_session_files(pid_t pid, ByteString const& metadata_path, ByteString const& socket_path)
{
    if (!metadata_path.is_empty())
        (void)Core::System::unlink(metadata_path);
    if (!socket_path.is_empty())
        (void)Core::System::unlink(socket_path);
    if (pid > 0) {
        auto grab_path = ByteString::formatted("{}/grab-{}.json", session_directory, pid);
        (void)Core::System::unlink(grab_path);
    }
}

Vector<SessionInfo> discover_sessions()
{
    Vector<SessionInfo> sessions;
    if (!FileSystem::is_directory(session_directory))
        return sessions;

    (void)Core::Directory::for_each_entry(session_directory, Core::DirIterator::SkipParentAndBaseDir, [&](Core::DirectoryEntry const& entry, Core::Directory const&) -> ErrorOr<IterationDecision> {
        if (!entry.name.starts_with("session-"sv) || !entry.name.ends_with(".json"sv))
            return IterationDecision::Continue;

        auto full_path = ByteString::formatted("{}/{}", session_directory, entry.name);
        auto file_or_err = Core::File::open(full_path, Core::File::OpenMode::Read);
        if (file_or_err.is_error())
            return IterationDecision::Continue;

        auto contents_or_err = file_or_err.value()->read_until_eof();
        if (contents_or_err.is_error())
            return IterationDecision::Continue;

        auto parsed = JsonParser::parse(StringView { contents_or_err.value().bytes() });
        if (parsed.is_error() || !parsed.value().is_object())
            return IterationDecision::Continue;

        auto const& obj = parsed.value().as_object();
        pid_t pid = static_cast<pid_t>(obj.get_i64("pid"sv).value_or(0));
        ByteString sock = obj.get_string("socket"sv).map([](auto const& s) { return s.to_byte_string(); }).value_or({});

        if (!is_pid_alive(pid) || sock.is_empty() || !FileSystem::exists(sock)) {
            cleanup_stale_session_files(pid, full_path, sock);
            return IterationDecision::Continue;
        }

        SessionInfo info;
        info.pid = pid;
        info.socket_path = move(sock);
        info.metadata_path = full_path;
        info.tty = obj.get_string("tty"sv).map([](auto const& s) { return s.to_byte_string(); }).value_or({});
        info.rex_block = obj.get_string("rex_block"sv).map([](auto const& s) { return s.to_byte_string(); }).value_or({});
        info.rex_session = obj.get_string("rex_session"sv).map([](auto const& s) { return s.to_byte_string(); }).value_or({});
        info.tmux_pane = obj.get_string("tmux_pane"sv).map([](auto const& s) { return s.to_byte_string(); }).value_or({});
        info.cwd = obj.get_string("cwd"sv).map([](auto const& s) { return s.to_byte_string(); }).value_or({});
        info.active_tab_id = obj.get_u64("active_tab_id"sv).value_or(0);
        info.agent_controlled = obj.get_bool("agent_controlled"sv).value_or(false);
        info.raw_json = obj;

        if (auto st = Core::System::stat(full_path); !st.is_error())
            info.mtime = st.value().st_mtime;

        sessions.append(move(info));
        return IterationDecision::Continue;
    });

    auto cur_rex_session = env_or_empty("REX_SESSION");
    auto cur_tmux_pane = env_or_empty("TMUX_PANE");

    auto score_session = [&](SessionInfo const& s) -> int {
        int score = 0;
        if (!cur_rex_session.is_empty() && s.rex_session == cur_rex_session)
            score += 100;
        if (!cur_tmux_pane.is_empty() && s.tmux_pane == cur_tmux_pane)
            score += 50;
        return score;
    };

    quick_sort(sessions, [&](SessionInfo const& a, SessionInfo const& b) {
        int sa = score_session(a);
        int sb = score_session(b);
        if (sa != sb)
            return sa > sb;
        if (a.mtime != b.mtime)
            return a.mtime > b.mtime;
        return a.pid > b.pid;
    });

    return sessions;
}

ErrorOr<ByteString> resolve_target_socket(Optional<ByteString> const& explicit_socket, Optional<pid_t> explicit_session)
{
    if (explicit_socket.has_value() && !explicit_socket->is_empty())
        return *explicit_socket;

    if (auto env_sock = env_or_empty("LADYBIRD_TERMINAL_SOCKET"); !env_sock.is_empty() && !explicit_session.has_value())
        return env_sock;

    auto sessions = discover_sessions();
    if (explicit_session.has_value()) {
        for (auto const& s : sessions) {
            if (s.pid == *explicit_session)
                return s.socket_path;
        }
        auto direct_sock = ByteString::formatted("{}/session-{}.sock", session_directory, *explicit_session);
        if (FileSystem::exists(direct_sock))
            return direct_sock;
        return Error::from_string_literal("No active ladybird terminal session found for specified PID");
    }

    if (sessions.is_empty())
        return Error::from_string_literal("No active ladybird terminal sessions found (start one with 'ladybird-term open' or 'ladybird --headless=terminal')");

    return sessions.first().socket_path;
}

ErrorOr<JsonObject> rpc_call(ByteString const& socket_path, StringView method, JsonObject const& params)
{
    auto socket = TRY(Core::LocalSocket::connect(socket_path));

    JsonObject req;
    req.set("id"sv, 1);
    req.set("method"sv, json_string(method));
    req.set("params"sv, params);

    auto payload = ByteString::formatted("{}\n", req.serialized());
    TRY(socket->write_until_depleted(payload.bytes()));

    ByteBuffer response_buf;
    u8 chunk[8192];
    while (true) {
        auto read_bytes = TRY(socket->read_some({ chunk, sizeof(chunk) }));
        if (read_bytes.is_empty())
            break;
        TRY(response_buf.try_append(read_bytes));

        auto span = response_buf.bytes();
        bool found_newline = false;
        for (size_t i = 0; i < span.size(); ++i) {
            if (span[i] == '\n') {
                found_newline = true;
                break;
            }
        }
        if (found_newline)
            break;
    }

    auto response_line = ByteString { reinterpret_cast<char const*>(response_buf.data()), response_buf.size() }.trim_whitespace();
    if (response_line.is_empty())
        return Error::from_string_literal("Empty response from ladybird terminal session");

    auto parsed = TRY(JsonParser::parse(response_line));
    if (!parsed.is_object())
        return Error::from_string_literal("Invalid JSON response from ladybird terminal session");

    return parsed.as_object();
}

ByteString find_ladybird_executable(StringView argv0)
{
    if (auto env_bin = env_or_empty("LADYBIRD_BIN"); !env_bin.is_empty() && FileSystem::exists(env_bin))
        return env_bin;

    char exe_buf[4096];
    ssize_t len = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (len > 0) {
        exe_buf[len] = '\0';
        auto dir = LexicalPath::dirname(StringView { exe_buf, static_cast<size_t>(len) });
        auto sibling = ByteString::formatted("{}/ladybird", dir);
        if (FileSystem::exists(sibling))
            return sibling;
    }

    if (!argv0.is_empty() && argv0.contains('/')) {
        auto dir = LexicalPath::dirname(argv0);
        auto sibling = ByteString::formatted("{}/ladybird", dir);
        if (FileSystem::exists(sibling))
            return sibling;
    }

    return "ladybird";
}

ByteString shell_quote(StringView arg)
{
    StringBuilder sb;
    sb.append('\'');
    for (char c : arg) {
        if (c == '\'')
            sb.append("'\\''"sv);
        else
            sb.append(c);
    }
    sb.append('\'');
    return sb.to_byte_string();
}

int spawn_and_wait(Vector<ByteString> const& argv)
{
    Vector<char*> c_args;
    for (auto const& arg : argv)
        c_args.append(const_cast<char*>(arg.characters()));
    c_args.append(nullptr);

    pid_t pid = ::fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        ::execvp(c_args[0], c_args.data());
        ::_exit(127);
    }

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR)
            return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

void print_usage()
{
    outln("Usage: ladybird-term [global options] <command> [args...]");
    outln("");
    outln("Global options:");
    outln("  --session, -s <pid>   Target a specific ladybird terminal session PID");
    outln("  --socket <path>       Target a specific control socket path");
    outln("  --tab <id>            Target a specific tab ID");
    outln("  --json                Output raw JSON result");
    outln("");
    outln("Commands:");
    outln("  open [--split right|below] [--dpr <n>] [--temporary-profile] [url...]");
    outln("  ls [--all] [--json]");
    outln("  status");
    outln("  snapshot [-i|--interactive] [--max-depth <n>]");
    outln("  click <@ref|x y> [--double] [--right] [--middle]");
    outln("  fill <@ref> <text> [--no-clear] [--submit]");
    outln("  type <text>");
    outln("  press <key>");
    outln("  hover <@ref|x y>");
    outln("  focus <@ref>");
    outln("  select <@ref> [value]");
    outln("  scroll [<@ref> | <dy> | <dx> <dy>]");
    outln("  eval <js>");
    outln("  html [@ref] [--inner]");
    outln("  text [@ref]");
    outln("  screenshot [path] [--full]");
    outln("  console [--clear]");
    outln("  navigate <url> [--wait]");
    outln("  load-html <html> [--wait]");
    outln("  back | forward | reload");
    outln("  wait [ms | --load]");
    outln("  tabs");
    outln("  new-tab [url] [--no-activate]");
    outln("  switch-tab <id>");
    outln("  close-tab [id]");
    outln("  find <query> | find-next | find-prev | find-end");
    outln("  zoom <level|in|out|reset>");
    outln("  highlight [@ref | --clear]");
    outln("  grabbed");
    outln("  done");
    outln("  quit");
}

Optional<double> parse_double(StringView sv)
{
    if (sv.is_empty())
        return {};
    auto str = sv.to_byte_string();
    char* end = nullptr;
    errno = 0;
    double val = ::strtod(str.characters(), &end);
    if (errno != 0 || end == str.characters() || *end != '\0')
        return {};
    return val;
}

Optional<i64> parse_i64(StringView sv)
{
    if (sv.is_empty())
        return {};
    auto str = sv.to_byte_string();
    char* end = nullptr;
    errno = 0;
    long long val = ::strtoll(str.characters(), &end, 10);
    if (errno != 0 || end == str.characters() || *end != '\0')
        return {};
    return static_cast<i64>(val);
}

bool is_ref_token(StringView sv)
{
    return sv.starts_with('@') || (sv.starts_with('e') && sv.length() >= 2 && parse_i64(sv.substring_view(1)).has_value());
}

void print_sessions_human(Vector<SessionInfo> const& sessions)
{
    if (sessions.is_empty()) {
        outln("No active ladybird terminal sessions.");
        return;
    }
    for (size_t i = 0; i < sessions.size(); ++i) {
        auto const& s = sessions[i];
        String active_url = ""_string;
        String active_title = ""_string;
        size_t tab_count = 0;
        if (auto tabs = s.raw_json.get_array("tabs"sv); tabs.has_value()) {
            tab_count = tabs->size();
            tabs->for_each([&](JsonValue const& v) {
                if (!v.is_object())
                    return;
                auto const& t = v.as_object();
                if (t.get_bool("active"sv).value_or(false)) {
                    active_url = t.get_string("url"sv).value_or(String {});
                    active_title = t.get_string("title"sv).value_or(String {});
                }
            });
        }
        outln("{} pid={} tabs={} agent={} socket={} url={} title={}",
            i == 0 ? "*"sv : " "sv,
            s.pid,
            tab_count,
            s.agent_controlled ? "yes"sv : "no"sv,
            s.socket_path,
            active_url,
            active_title);
    }
}

void print_tabs_human(JsonObject const& result)
{
    auto tabs = result.get_array("tabs"sv);
    if (!tabs.has_value() || tabs->is_empty()) {
        outln("No open tabs.");
        return;
    }
    tabs->for_each([](JsonValue const& val) {
        if (!val.is_object())
            return;
        auto const& t = val.as_object();
        bool active = t.get_bool("active"sv).value_or(false);
        u64 id = t.get_u64("id"sv).value_or(0);
        auto title = t.get_string("title"sv).value_or(String {});
        auto url = t.get_string("url"sv).value_or(String {});
        bool loading = t.get_bool("loading"sv).value_or(false);
        outln("{} [{}] {}{} ({})",
            active ? "*"sv : " "sv,
            id,
            loading ? "[loading] "sv : ""sv,
            title.is_empty() ? "(untitled)"_string : title,
            url);
    });
}

void print_status_human(JsonObject const& result)
{
    outln("PID:      {}", result.get_i64("pid"sv).value_or(0));
    outln("Socket:   {}", result.get_string("socket"sv).value_or(String {}));
    if (auto tty = result.get_string("tty"sv); tty.has_value() && !tty->is_empty())
        outln("TTY:      {}", *tty);
    outln("Agent:    {}", result.get_bool("agent_controlled"sv).value_or(false) ? "controlled"sv : "idle"sv);
    outln("Active:   tab {} — {} ({})",
        result.get_u64("active_tab_id"sv).value_or(0),
        result.get_string("title"sv).value_or(String {}),
        result.get_string("url"sv).value_or(String {}));
    if (auto tabs = result.get_array("tabs"sv); tabs.has_value() && tabs->size() > 1) {
        outln("Tabs:");
        print_tabs_human(result);
    }
}

int handle_open_command(StringView argv0, Vector<StringView> const& args, bool json_output)
{
    Optional<ByteString> split_dir;
    Optional<ByteString> dpr;
    Optional<ByteString> control_socket;
    bool temporary_profile = false;
    Vector<ByteString> urls;

    for (size_t i = 0; i < args.size(); ++i) {
        auto arg = args[i];
        if (arg == "--split"sv && i + 1 < args.size()) {
            split_dir = args[++i].to_byte_string();
        } else if (arg.starts_with("--split="sv)) {
            split_dir = arg.substring_view(8).to_byte_string();
        } else if (arg == "--dpr"sv && i + 1 < args.size()) {
            dpr = args[++i].to_byte_string();
        } else if (arg.starts_with("--dpr="sv)) {
            dpr = arg.substring_view(6).to_byte_string();
        } else if (arg == "--control-socket"sv && i + 1 < args.size()) {
            control_socket = args[++i].to_byte_string();
        } else if (arg == "--temporary-profile"sv) {
            temporary_profile = true;
        } else {
            urls.append(arg.to_byte_string());
        }
    }

    auto ladybird_bin = find_ladybird_executable(argv0);
    Vector<ByteString> cmd;
    cmd.append(ladybird_bin);
    cmd.append("--headless=terminal");
    if (dpr.has_value()) {
        cmd.append("--dpr");
        cmd.append(*dpr);
    }
    if (temporary_profile)
        cmd.append("--temporary-profile");
    if (control_socket.has_value()) {
        cmd.append("--control-socket");
        cmd.append(*control_socket);
    }
    for (auto const& url : urls)
        cmd.append(url);

    if (!split_dir.has_value()) {
        Vector<char*> c_args;
        for (auto const& a : cmd)
            c_args.append(const_cast<char*>(a.characters()));
        c_args.append(nullptr);
        ::execvp(c_args[0], c_args.data());
        warnln("ladybird-term: failed to exec '{}': {}", ladybird_bin, strerror(errno));
        return 1;
    }

    if (*split_dir != "right"sv && *split_dir != "below"sv) {
        warnln("ladybird-term: --split must be 'right' or 'below'");
        return 2;
    }

    // Snapshot existing PIDs so we can detect the newly spawned session.
    Vector<pid_t> existing_pids;
    for (auto const& s : discover_sessions())
        existing_pids.append(s.pid);

    auto rex_block = env_or_empty("REX_BLOCK");
    auto tmux_pane = env_or_empty("TMUX_PANE");

    int spawn_rc = 1;
    if (!rex_block.is_empty()) {
        Vector<ByteString> rex_cmd;
        rex_cmd.append("rex");
        rex_cmd.append("split");
        rex_cmd.append(*split_dir == "right"sv ? "--right" : "--below");
        rex_cmd.append("--");
        for (auto const& a : cmd)
            rex_cmd.append(a);
        spawn_rc = spawn_and_wait(rex_cmd);
    } else if (!tmux_pane.is_empty()) {
        StringBuilder joined;
        for (size_t i = 0; i < cmd.size(); ++i) {
            if (i > 0)
                joined.append(' ');
            joined.append(shell_quote(cmd[i]));
        }
        Vector<ByteString> tmux_cmd;
        tmux_cmd.append("tmux");
        tmux_cmd.append("split-window");
        tmux_cmd.append(*split_dir == "right"sv ? "-h" : "-v");
        tmux_cmd.append(joined.to_byte_string());
        spawn_rc = spawn_and_wait(tmux_cmd);
    } else {
        warnln("ladybird-term: --split requires REX_BLOCK or TMUX_PANE to be set");
        return 1;
    }

    if (spawn_rc != 0) {
        warnln("ladybird-term: failed to spawn split pane (exit code {})", spawn_rc);
        return spawn_rc;
    }

    // Wait up to 10s for the new session's control socket to appear.
    Optional<SessionInfo> new_session;
    for (int attempt = 0; attempt < 200; ++attempt) {
        auto current = discover_sessions();
        for (auto const& s : current) {
            if (!existing_pids.contains_slow(s.pid)) {
                new_session = s;
                break;
            }
        }
        if (new_session.has_value())
            break;
        ::usleep(50 * 1000);
    }

    if (!new_session.has_value()) {
        warnln("ladybird-term: timed out waiting for new terminal browser session to appear");
        return 1;
    }

    if (json_output) {
        outln("{}", new_session->raw_json.serialized());
    } else {
        outln("Opened session pid={} socket={}", new_session->pid, new_session->socket_path);
    }
    return 0;
}

}

ErrorOr<int> ladybird_main(Main::Arguments arguments)
{
    StringView argv0 = arguments.strings.is_empty() ? "ladybird-term"sv : arguments.strings[0];

    Optional<pid_t> explicit_session;
    Optional<ByteString> explicit_socket;
    Optional<u64> explicit_tab;
    bool json_output = false;

    Vector<StringView> remaining;
    for (size_t i = 1; i < arguments.strings.size(); ++i) {
        auto arg = arguments.strings[i];
        if ((arg == "--session"sv || arg == "-s"sv) && i + 1 < arguments.strings.size()) {
            auto parsed = parse_i64(arguments.strings[++i]);
            if (!parsed.has_value() || *parsed <= 0) {
                warnln("ladybird-term: invalid --session PID");
                return 2;
            }
            explicit_session = static_cast<pid_t>(*parsed);
        } else if (arg.starts_with("--session="sv)) {
            auto parsed = parse_i64(arg.substring_view(10));
            if (!parsed.has_value() || *parsed <= 0) {
                warnln("ladybird-term: invalid --session PID");
                return 2;
            }
            explicit_session = static_cast<pid_t>(*parsed);
        } else if (arg == "--socket"sv && i + 1 < arguments.strings.size()) {
            explicit_socket = arguments.strings[++i].to_byte_string();
        } else if (arg.starts_with("--socket="sv)) {
            explicit_socket = arg.substring_view(9).to_byte_string();
        } else if (arg == "--tab"sv && i + 1 < arguments.strings.size()) {
            auto parsed = parse_i64(arguments.strings[++i]);
            if (!parsed.has_value() || *parsed <= 0) {
                warnln("ladybird-term: invalid --tab ID");
                return 2;
            }
            explicit_tab = static_cast<u64>(*parsed);
        } else if (arg.starts_with("--tab="sv)) {
            auto parsed = parse_i64(arg.substring_view(6));
            if (!parsed.has_value() || *parsed <= 0) {
                warnln("ladybird-term: invalid --tab ID");
                return 2;
            }
            explicit_tab = static_cast<u64>(*parsed);
        } else if (arg == "--json"sv) {
            json_output = true;
        } else if ((arg == "-h"sv || arg == "--help"sv) && remaining.is_empty()) {
            print_usage();
            return 0;
        } else {
            remaining.append(arg);
        }
    }

    if (remaining.is_empty()) {
        print_usage();
        return 0;
    }

    auto command = remaining[0];
    Vector<StringView> cmd_args;
    for (size_t i = 1; i < remaining.size(); ++i)
        cmd_args.append(remaining[i]);

    if (command == "help"sv) {
        print_usage();
        return 0;
    }

    if (command == "open"sv)
        return handle_open_command(argv0, cmd_args, json_output);

    if (command == "ls"sv) {
        bool show_all = false;
        for (auto const& a : cmd_args) {
            if (a == "--all"sv || a == "-a"sv)
                show_all = true;
        }
        auto sessions = discover_sessions();
        if (!show_all) {
            auto cur_rex = env_or_empty("REX_SESSION");
            auto cur_tmux = env_or_empty("TMUX_PANE");
            if (!cur_rex.is_empty() || !cur_tmux.is_empty()) {
                Vector<SessionInfo> filtered;
                for (auto const& s : sessions) {
                    if ((!cur_rex.is_empty() && s.rex_session == cur_rex) || (!cur_tmux.is_empty() && s.tmux_pane == cur_tmux))
                        filtered.append(s);
                }
                if (!filtered.is_empty())
                    sessions = move(filtered);
            }
        }
        if (json_output) {
            JsonArray arr;
            for (auto const& s : sessions)
                arr.must_append(s.raw_json);
            outln("{}", arr.serialized());
        } else {
            print_sessions_human(sessions);
        }
        return 0;
    }

    auto socket_path_or_err = resolve_target_socket(explicit_socket, explicit_session);
    if (socket_path_or_err.is_error()) {
        warnln("ladybird-term: {}", socket_path_or_err.error());
        return 1;
    }
    auto socket_path = socket_path_or_err.release_value();

    StringView rpc_method = command;
    JsonObject params;
    if (explicit_tab.has_value())
        params.set("tab"sv, *explicit_tab);

    if (command == "status"sv || command == "done"sv || command == "quit"sv || command == "tabs"sv
        || command == "back"sv || command == "forward"sv || command == "reload"sv || command == "grabbed"sv) {
        // No extra args required.
    } else if (command == "snapshot"sv) {
        for (size_t i = 0; i < cmd_args.size(); ++i) {
            auto a = cmd_args[i];
            if (a == "-i"sv || a == "--interactive"sv) {
                params.set("interactive"sv, true);
            } else if (a == "--max-depth"sv && i + 1 < cmd_args.size()) {
                if (auto d = parse_i64(cmd_args[++i]); d.has_value())
                    params.set("max_depth"sv, *d);
            }
        }
    } else if (command == "click"sv) {
        Vector<StringView> pos;
        for (auto const& a : cmd_args) {
            if (a == "--double"sv)
                params.set("double"sv, true);
            else if (a == "--right"sv)
                params.set("button"sv, "right"_string);
            else if (a == "--middle"sv)
                params.set("button"sv, "middle"_string);
            else
                pos.append(a);
        }
        if (pos.size() == 1 && is_ref_token(pos[0])) {
            params.set("ref"sv, json_string(pos[0]));
        } else if (pos.size() >= 2) {
            auto x = parse_double(pos[0]);
            auto y = parse_double(pos[1]);
            if (!x.has_value() || !y.has_value()) {
                warnln("ladybird-term: click expects <@ref> or <x> <y>");
                return 2;
            }
            params.set("x"sv, *x);
            params.set("y"sv, *y);
        } else {
            warnln("ladybird-term: click expects <@ref> or <x> <y>");
            return 2;
        }
    } else if (command == "fill"sv) {
        Vector<StringView> pos;
        for (auto const& a : cmd_args) {
            if (a == "--submit"sv)
                params.set("submit"sv, true);
            else if (a == "--no-clear"sv)
                params.set("clear"sv, false);
            else
                pos.append(a);
        }
        if (pos.size() < 2) {
            warnln("ladybird-term: fill expects <@ref> <text>");
            return 2;
        }
        params.set("ref"sv, json_string(pos[0]));
        StringBuilder text;
        for (size_t i = 1; i < pos.size(); ++i) {
            if (i > 1)
                text.append(' ');
            text.append(pos[i]);
        }
        params.set("text"sv, json_string(text.string_view()));
    } else if (command == "type"sv) {
        if (cmd_args.is_empty()) {
            warnln("ladybird-term: type expects <text>");
            return 2;
        }
        StringBuilder text;
        for (size_t i = 0; i < cmd_args.size(); ++i) {
            if (i > 0)
                text.append(' ');
            text.append(cmd_args[i]);
        }
        params.set("text"sv, json_string(text.string_view()));
    } else if (command == "press"sv) {
        if (cmd_args.is_empty()) {
            warnln("ladybird-term: press expects <key>");
            return 2;
        }
        params.set("key"sv, json_string(cmd_args[0]));
    } else if (command == "hover"sv) {
        if (cmd_args.size() == 1 && is_ref_token(cmd_args[0])) {
            params.set("ref"sv, json_string(cmd_args[0]));
        } else if (cmd_args.size() >= 2) {
            auto x = parse_double(cmd_args[0]);
            auto y = parse_double(cmd_args[1]);
            if (!x.has_value() || !y.has_value()) {
                warnln("ladybird-term: hover expects <@ref> or <x> <y>");
                return 2;
            }
            params.set("x"sv, *x);
            params.set("y"sv, *y);
        } else {
            warnln("ladybird-term: hover expects <@ref> or <x> <y>");
            return 2;
        }
    } else if (command == "focus"sv) {
        if (cmd_args.is_empty()) {
            warnln("ladybird-term: focus expects <@ref>");
            return 2;
        }
        params.set("ref"sv, json_string(cmd_args[0]));
    } else if (command == "select"sv) {
        if (cmd_args.is_empty()) {
            warnln("ladybird-term: select expects <@ref> [value]");
            return 2;
        }
        params.set("ref"sv, json_string(cmd_args[0]));
        if (cmd_args.size() >= 2)
            params.set("value"sv, json_string(cmd_args[1]));
    } else if (command == "scroll"sv) {
        Vector<StringView> pos;
        for (size_t i = 0; i < cmd_args.size(); ++i) {
            auto a = cmd_args[i];
            if (a == "--dx"sv && i + 1 < cmd_args.size()) {
                if (auto v = parse_double(cmd_args[++i]); v.has_value())
                    params.set("dx"sv, *v);
            } else if (a == "--dy"sv && i + 1 < cmd_args.size()) {
                if (auto v = parse_double(cmd_args[++i]); v.has_value())
                    params.set("dy"sv, *v);
            } else {
                pos.append(a);
            }
        }
        if (pos.size() == 1) {
            if (is_ref_token(pos[0])) {
                params.set("ref"sv, json_string(pos[0]));
            } else if (auto dy = parse_double(pos[0]); dy.has_value()) {
                params.set("dy"sv, *dy);
            }
        } else if (pos.size() >= 2) {
            if (auto dx = parse_double(pos[0]); dx.has_value())
                params.set("dx"sv, *dx);
            if (auto dy = parse_double(pos[1]); dy.has_value())
                params.set("dy"sv, *dy);
        }
    } else if (command == "eval"sv) {
        if (cmd_args.is_empty()) {
            warnln("ladybird-term: eval expects <js>");
            return 2;
        }
        StringBuilder script;
        for (size_t i = 0; i < cmd_args.size(); ++i) {
            if (i > 0)
                script.append(' ');
            script.append(cmd_args[i]);
        }
        params.set("script"sv, json_string(script.string_view()));
    } else if (command == "html"sv) {
        for (auto const& a : cmd_args) {
            if (a == "--inner"sv)
                params.set("inner"sv, true);
            else if (is_ref_token(a))
                params.set("ref"sv, json_string(a));
        }
    } else if (command == "text"sv) {
        if (!cmd_args.is_empty())
            params.set("ref"sv, json_string(cmd_args[0]));
    } else if (command == "screenshot"sv) {
        for (auto const& a : cmd_args) {
            if (a == "--full"sv)
                params.set("full"sv, true);
            else
                params.set("path"sv, json_string(a));
        }
    } else if (command == "console"sv) {
        for (auto const& a : cmd_args) {
            if (a == "--clear"sv)
                params.set("clear"sv, true);
        }
    } else if (command == "navigate"sv || command == "goto"sv) {
        rpc_method = "navigate"sv;
        for (auto const& a : cmd_args) {
            if (a == "--wait"sv)
                params.set("wait"sv, true);
            else if (!params.has("url"sv))
                params.set("url"sv, json_string(a));
        }
        if (!params.has("url"sv)) {
            warnln("ladybird-term: navigate expects <url>");
            return 2;
        }
    } else if (command == "load-html"sv) {
        rpc_method = "load_html"sv;
        StringBuilder html;
        for (auto const& a : cmd_args) {
            if (a == "--wait"sv) {
                params.set("wait"sv, true);
            } else {
                if (!html.is_empty())
                    html.append(' ');
                html.append(a);
            }
        }
        if (html.is_empty()) {
            warnln("ladybird-term: load-html expects <html>");
            return 2;
        }
        params.set("html"sv, json_string(html.string_view()));
    } else if (command == "wait"sv) {
        for (auto const& a : cmd_args) {
            if (a == "--load"sv) {
                params.set("load"sv, true);
            } else if (auto ms = parse_i64(a); ms.has_value()) {
                params.set("ms"sv, *ms);
            }
        }
    } else if (command == "new-tab"sv) {
        rpc_method = "new_tab"sv;
        for (auto const& a : cmd_args) {
            if (a == "--no-activate"sv)
                params.set("activate"sv, false);
            else if (!params.has("url"sv))
                params.set("url"sv, json_string(a));
        }
    } else if (command == "switch-tab"sv) {
        rpc_method = "switch_tab"sv;
        if (cmd_args.is_empty()) {
            warnln("ladybird-term: switch-tab expects <id>");
            return 2;
        }
        auto id = parse_i64(cmd_args[0]);
        if (!id.has_value() || *id <= 0) {
            warnln("ladybird-term: invalid tab id");
            return 2;
        }
        params.set("id"sv, static_cast<u64>(*id));
    } else if (command == "close-tab"sv) {
        rpc_method = "close_tab"sv;
        if (!cmd_args.is_empty()) {
            auto id = parse_i64(cmd_args[0]);
            if (!id.has_value() || *id <= 0) {
                warnln("ladybird-term: invalid tab id");
                return 2;
            }
            params.set("id"sv, static_cast<u64>(*id));
        }
    } else if (command == "find"sv) {
        if (cmd_args.is_empty()) {
            warnln("ladybird-term: find expects <query>");
            return 2;
        }
        StringBuilder q;
        for (size_t i = 0; i < cmd_args.size(); ++i) {
            if (i > 0)
                q.append(' ');
            q.append(cmd_args[i]);
        }
        params.set("query"sv, json_string(q.string_view()));
    } else if (command == "find-next"sv) {
        rpc_method = "find"sv;
        params.set("next"sv, true);
    } else if (command == "find-prev"sv) {
        rpc_method = "find"sv;
        params.set("prev"sv, true);
    } else if (command == "find-end"sv) {
        rpc_method = "find"sv;
        params.set("end"sv, true);
    } else if (command == "zoom"sv) {
        if (cmd_args.is_empty()) {
            warnln("ladybird-term: zoom expects <level|in|out|reset>");
            return 2;
        }
        auto arg = cmd_args[0];
        if (arg == "in"sv || arg == "+"sv) {
            params.set("delta"sv, 1);
        } else if (arg == "out"sv || arg == "-"sv) {
            params.set("delta"sv, -1);
        } else if (arg == "reset"sv || arg == "0"sv) {
            params.set("reset"sv, true);
        } else if (auto lvl = parse_double(arg); lvl.has_value()) {
            params.set("level"sv, *lvl);
        } else {
            warnln("ladybird-term: invalid zoom value '{}'", arg);
            return 2;
        }
    } else if (command == "highlight"sv) {
        if (cmd_args.is_empty() || cmd_args[0] == "--clear"sv || cmd_args[0] == "clear"sv) {
            params.set("clear"sv, true);
        } else {
            params.set("ref"sv, json_string(cmd_args[0]));
        }
    } else {
        warnln("ladybird-term: unknown command '{}'", command);
        print_usage();
        return 2;
    }

    auto response_or_err = rpc_call(socket_path, rpc_method, params);
    if (response_or_err.is_error()) {
        warnln("ladybird-term: {}", response_or_err.error());
        return 1;
    }
    auto response = response_or_err.release_value();

    bool ok = response.get_bool("ok"sv).value_or(false);
    if (!ok) {
        auto err = response.get_string("error"sv).value_or("Unknown error"_string);
        if (json_output)
            outln("{}", response.serialized());
        else
            warnln("Error: {}", err);
        return 1;
    }

    auto result_val = response.get("result"sv).value_or(JsonValue {});
    if (json_output) {
        outln("{}", result_val.serialized());
        return 0;
    }

    if (!result_val.is_object()) {
        outln("{}", result_val.serialized());
        return 0;
    }
    auto const& result = result_val.as_object();

    if (rpc_method == "status"sv || rpc_method == "done"sv) {
        print_status_human(result);
    } else if (rpc_method == "snapshot"sv) {
        auto url = result.get_string("url"sv).value_or(String {});
        auto title = result.get_string("title"sv).value_or(String {});
        auto tree = result.get_string("tree"sv).value_or(String {});
        outln("# {} ({})", title.is_empty() ? "(untitled)"_string : title, url);
        if (!tree.is_empty())
            out("{}", tree);
    } else if (rpc_method == "eval"sv) {
        outln("{}", result.get_string("display"sv).value_or(String {}));
    } else if (rpc_method == "html"sv) {
        outln("{}", result.get_string("html"sv).value_or(String {}));
    } else if (rpc_method == "text"sv) {
        outln("{}", result.get_string("text"sv).value_or(String {}));
    } else if (rpc_method == "screenshot"sv) {
        outln("{}", result.get_string("path"sv).value_or(String {}));
    } else if (rpc_method == "console"sv) {
        if (auto entries = result.get_array("entries"sv); entries.has_value()) {
            entries->for_each([](JsonValue const& v) {
                if (!v.is_object())
                    return;
                auto const& e = v.as_object();
                outln("[{}] {}", e.get_string("level"sv).value_or("log"_string), e.get_string("text"sv).value_or(String {}));
            });
        }
    } else if (rpc_method == "tabs"sv) {
        print_tabs_human(result);
    } else if (rpc_method == "new_tab"sv) {
        outln("Opened tab {} ({})", result.get_u64("id"sv).value_or(0), result.get_string("url"sv).value_or(String {}));
    } else if (rpc_method == "switch_tab"sv) {
        outln("Switched to tab {}", result.get_u64("active_tab_id"sv).value_or(0));
    } else if (rpc_method == "close_tab"sv) {
        outln("Closed tab {}", result.get_u64("closed_tab_id"sv).value_or(0));
    } else if (rpc_method == "find"sv) {
        if (result.get_bool("ended"sv).value_or(false))
            outln("Find cleared.");
        else
            outln("Matches: {}/{}", result.get_u64("current"sv).value_or(0), result.get_u64("total"sv).value_or(0));
    } else if (rpc_method == "zoom"sv) {
        double z = result.get_double_with_precision_loss("zoom"sv).value_or(1.0);
        outln("Zoom: {}%", static_cast<int>(z * 100.0 + 0.5));
    } else if (rpc_method == "grabbed"sv) {
        auto grabbed = result.get("grabbed"sv);
        if (!grabbed.has_value() || !grabbed->is_object()) {
            outln("No grabbed element (press Ctrl+G in the terminal browser to pick one).");
        } else {
            auto const& g = grabbed->as_object();
            outln("Tab:     {}", g.get_u64("tab_id"sv).value_or(0));
            outln("Node ID: {}", g.get_i64("node_id"sv).value_or(0));
            outln("URL:     {}", g.get_string("url"sv).value_or(String {}));
            outln("HTML:\n{}", g.get_string("outer_html"sv).value_or(String {}));
        }
    } else {
        outln("{}", result.serialized());
    }

    return 0;
}
