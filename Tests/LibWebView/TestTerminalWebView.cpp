/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Utf16FlyString.h>
#include <LibTest/TestCase.h>
#include <LibWebCommon/WebView/AccessibilityNodeData.h>
#include <LibWebView/TerminalAgentServer.h>
#include <LibWebView/TerminalInputParser.h>

TEST_CASE(terminal_input_parser_color_scheme_mode_2031)
{
    WebView::TerminalInputParser parser;

    auto dark_events = parser.parse("\x1b[?997;1n"sv.bytes());
    EXPECT_EQ(dark_events.size(), 1u);
    if (dark_events.size() != 1u)
        return;
    EXPECT(dark_events[0].has<WebView::TerminalColorScheme>());
    EXPECT(dark_events[0].get<WebView::TerminalColorScheme>().is_dark);

    auto light_events = parser.parse("\x1b[?997;2n"sv.bytes());
    EXPECT_EQ(light_events.size(), 1u);
    if (light_events.size() != 1u)
        return;
    EXPECT(light_events[0].has<WebView::TerminalColorScheme>());
    EXPECT(!light_events[0].get<WebView::TerminalColorScheme>().is_dark);

    // Chunked delivery across reads
    auto part1 = parser.parse("\x1b[?99"sv.bytes());
    EXPECT(part1.is_empty());
    auto part2 = parser.parse("7;1n"sv.bytes());
    EXPECT_EQ(part2.size(), 1u);
    if (part2.size() != 1u)
        return;
    EXPECT(part2[0].has<WebView::TerminalColorScheme>());
    EXPECT(part2[0].get<WebView::TerminalColorScheme>().is_dark);
}

TEST_CASE(terminal_input_parser_in_band_resize_mode_2048)
{
    WebView::TerminalInputParser parser;

    // CSI 48 ; rows ; cols ; height_px ; width_px t
    auto events = parser.parse("\x1b[48;40;120;800;1440t"sv.bytes());
    EXPECT_EQ(events.size(), 1u);
    if (events.size() != 1u)
        return;
    EXPECT(events[0].has<WebView::TerminalInBandSizeReport>());

    auto report = events[0].get<WebView::TerminalInBandSizeReport>();
    EXPECT_EQ(report.rows, 40);
    EXPECT_EQ(report.columns, 120);
    EXPECT_EQ(report.pixel_size.width(), 1440);
    EXPECT_EQ(report.pixel_size.height(), 800);

    // Chunked delivery
    auto part1 = parser.parse("\x1b[48;24;80;"sv.bytes());
    EXPECT(part1.is_empty());
    auto part2 = parser.parse("480;640t"sv.bytes());
    EXPECT_EQ(part2.size(), 1u);
    if (part2.size() != 1u)
        return;
    EXPECT(part2[0].has<WebView::TerminalInBandSizeReport>());
    auto report2 = part2[0].get<WebView::TerminalInBandSizeReport>();
    EXPECT_EQ(report2.rows, 24);
    EXPECT_EQ(report2.columns, 80);
    EXPECT_EQ(report2.pixel_size.width(), 640);
    EXPECT_EQ(report2.pixel_size.height(), 480);
}

TEST_CASE(terminal_agent_snapshot_builds_refs_and_filters_interactive)
{
    Vector<WebView::AccessibilityNodeData> nodes;

    WebView::AccessibilityNodeData doc;
    doc.id = 1;
    doc.parent_id = -1;
    doc.child_ids = { 2, 3, 4, 5, 6 };
    doc.role = Utf16FlyString::from_utf8("document"sv);
    doc.name = "Demo Page"_string;
    doc.bounds = { 0, 0, 800, 600 };
    nodes.append(move(doc));

    WebView::AccessibilityNodeData heading;
    heading.id = 2;
    heading.parent_id = 1;
    heading.role = Utf16FlyString::from_utf8("heading"sv);
    heading.name = "Welcome"_string;
    heading.heading_level = 1;
    heading.bounds = { 10, 10, 200, 30 };
    nodes.append(move(heading));

    WebView::AccessibilityNodeData input;
    input.id = 3;
    input.parent_id = 1;
    input.role = Utf16FlyString::from_utf8("textbox"sv);
    input.name = "Email"_string;
    input.is_editable = true;
    input.is_focused = true;
    input.bounds = { 10, 50, 240, 28 };
    input.details.ensure().value = "user@example.com"_string;
    nodes.append(move(input));

    WebView::AccessibilityNodeData submit;
    submit.id = 4;
    submit.parent_id = 1;
    submit.role = Utf16FlyString::from_utf8("button"sv);
    submit.name = "Sign In"_string;
    submit.bounds = { 10, 90, 100, 32 };
    nodes.append(move(submit));

    WebView::AccessibilityNodeData link;
    link.id = 5;
    link.parent_id = 1;
    link.role = Utf16FlyString::from_utf8("link"sv);
    link.name = "Docs"_string;
    link.bounds = { 10, 140, 60, 20 };
    link.details.ensure().url = "https://example.com/docs"_string;
    nodes.append(move(link));

    WebView::AccessibilityNodeData checkbox;
    checkbox.id = 6;
    checkbox.parent_id = 1;
    checkbox.role = Utf16FlyString::from_utf8("checkbox"sv);
    checkbox.name = "Remember me"_string;
    checkbox.checked_state = WebView::AccessibilityNodeData::CheckedState::Checked;
    checkbox.bounds = { 10, 170, 20, 20 };
    nodes.append(move(checkbox));

    WebView::resolve_accessibility_bounds(nodes);

    auto full = WebView::TerminalAgentServer::build_accessibility_snapshot(nodes, false);
    EXPECT(full.tree.contains("- document \"Demo Page\"\n"sv));
    EXPECT(full.tree.contains("  - heading \"Welcome\" [ref=e1] [level=1]\n"sv));
    EXPECT(full.tree.contains("  - textbox \"Email\" [ref=e2] [focused] value=\"user@example.com\"\n"sv));
    EXPECT(full.tree.contains("  - button \"Sign In\" [ref=e3]\n"sv));
    EXPECT(full.tree.contains("  - link \"Docs\" [ref=e4] url=\"https://example.com/docs\"\n"sv));
    EXPECT(full.tree.contains("  - checkbox \"Remember me\" [ref=e5] [checked]\n"sv));
    EXPECT_EQ(full.refs.size(), 5u);
    if (full.refs.size() != 5u)
        return;
    EXPECT_EQ(full.refs[1].ref, "e2"sv);
    EXPECT_EQ(full.refs[1].node_id, 3);
    EXPECT(full.refs[1].is_editable);
    EXPECT(full.refs[1].is_focused);

    auto interactive = WebView::TerminalAgentServer::build_accessibility_snapshot(nodes, true);
    EXPECT(!interactive.tree.contains("heading"sv));
    EXPECT(interactive.tree.contains("- textbox \"Email\" [ref=e1] [focused] value=\"user@example.com\"\n"sv));
    EXPECT(interactive.tree.contains("- button \"Sign In\" [ref=e2]\n"sv));
    EXPECT(interactive.tree.contains("- link \"Docs\" [ref=e3] url=\"https://example.com/docs\"\n"sv));
    EXPECT(interactive.tree.contains("- checkbox \"Remember me\" [ref=e4] [checked]\n"sv));
    EXPECT_EQ(interactive.refs.size(), 4u);
    if (interactive.refs.size() != 4u)
        return;
    EXPECT_EQ(interactive.refs[0].node_id, 3);
    EXPECT_EQ(interactive.refs[3].node_id, 6);

    auto shallow = WebView::TerminalAgentServer::build_accessibility_snapshot(nodes, false, 0);
    EXPECT(shallow.tree.contains("- document \"Demo Page\"\n"sv));
    EXPECT(!shallow.tree.contains("heading"sv));
    EXPECT(shallow.refs.is_empty());
}

TEST_CASE(terminal_agent_snapshot_handles_states_escaping_and_empty)
{
    auto empty = WebView::TerminalAgentServer::build_accessibility_snapshot({}, false);
    EXPECT(empty.tree.is_empty());
    EXPECT(empty.refs.is_empty());

    Vector<WebView::AccessibilityNodeData> nodes;

    WebView::AccessibilityNodeData root;
    root.id = 10;
    root.parent_id = -1;
    root.child_ids = { 11, 12 };
    root.role = Utf16FlyString::from_utf8("WebArea"sv);
    root.name = "Line 1\nLine \"2\""_string;
    nodes.append(move(root));

    WebView::AccessibilityNodeData toggle;
    toggle.id = 11;
    toggle.parent_id = 10;
    toggle.role = Utf16FlyString::from_utf8("button"sv);
    toggle.name = "Menu"_string;
    toggle.expanded_state = WebView::AccessibilityNodeData::ExpandedState::Expanded;
    toggle.pressed_state = WebView::AccessibilityNodeData::PressedState::Pressed;
    toggle.is_disabled = true;
    nodes.append(move(toggle));

    WebView::AccessibilityNodeData item;
    item.id = 12;
    item.parent_id = 10;
    item.role = Utf16FlyString::from_utf8("option"sv);
    item.name = "Choice A"_string;
    item.is_selected = true;
    item.checked_state = WebView::AccessibilityNodeData::CheckedState::Mixed;
    nodes.append(move(item));

    auto snap = WebView::TerminalAgentServer::build_accessibility_snapshot(nodes, false);
    EXPECT(snap.tree.contains("- webarea \"Line 1 Line \\\"2\\\"\"\n"sv));
    EXPECT(snap.tree.contains("  - button \"Menu\" [ref=e1] [disabled] [expanded] [pressed]\n"sv));
    EXPECT(snap.tree.contains("  - option \"Choice A\" [ref=e2] [selected] [checked=mixed]\n"sv));
    EXPECT_EQ(snap.refs.size(), 2u);
    if (snap.refs.size() != 2u)
        return;
    EXPECT(snap.refs[0].is_disabled);
    EXPECT(snap.refs[1].is_selected);
}

TEST_CASE(terminal_input_parser_ignores_invalid_mode_2031_and_2048)
{
    WebView::TerminalInputParser parser;

    // Invalid color scheme value (only 1 or 2 are valid)
    auto bad_scheme = parser.parse("\x1b[?997;3n"sv.bytes());
    EXPECT(bad_scheme.is_empty());

    // Malformed / wrong-arity mode 2048 report should be ignored
    auto bad_resize = parser.parse("\x1b[48;30;80;600t"sv.bytes());
    EXPECT(bad_resize.is_empty());

    // Back-to-back valid 2031 + 2048 reports in a single read
    auto combined = parser.parse("\x1b[?997;2n\x1b[48;30;100;600;1000t"sv.bytes());
    EXPECT_EQ(combined.size(), 2u);
    if (combined.size() != 2u)
        return;
    EXPECT(combined[0].has<WebView::TerminalColorScheme>());
    EXPECT(!combined[0].get<WebView::TerminalColorScheme>().is_dark);
    EXPECT(combined[1].has<WebView::TerminalInBandSizeReport>());
    EXPECT_EQ(combined[1].get<WebView::TerminalInBandSizeReport>().rows, 30);
    EXPECT_EQ(combined[1].get<WebView::TerminalInBandSizeReport>().columns, 100);
}

TEST_CASE(accessibility_snapshot_preserves_option_ancestry)
{
    Vector<WebView::AccessibilityNodeData> nodes;

    WebView::AccessibilityNodeData root;
    root.id = 1;
    root.role = Utf16FlyString::from_utf8("WebArea"sv);
    root.child_ids = { 10, 20 };
    nodes.append(move(root));

    WebView::AccessibilityNodeData select1;
    select1.id = 10;
    select1.parent_id = 1;
    select1.role = Utf16FlyString::from_utf8("combobox"sv);
    select1.name = "First"_string;
    select1.child_ids = { 11 };
    nodes.append(move(select1));

    WebView::AccessibilityNodeData opt1;
    opt1.id = 11;
    opt1.parent_id = 10;
    opt1.role = Utf16FlyString::from_utf8("option"sv);
    opt1.name = "Same"_string;
    nodes.append(move(opt1));

    WebView::AccessibilityNodeData select2;
    select2.id = 20;
    select2.parent_id = 1;
    select2.role = Utf16FlyString::from_utf8("combobox"sv);
    select2.name = "Second"_string;
    select2.child_ids = { 21 };
    nodes.append(move(select2));

    WebView::AccessibilityNodeData optgroup;
    optgroup.id = 21;
    optgroup.parent_id = 20;
    optgroup.role = Utf16FlyString::from_utf8("group"sv);
    optgroup.child_ids = { 22 };
    nodes.append(move(optgroup));

    WebView::AccessibilityNodeData opt2;
    opt2.id = 22;
    opt2.parent_id = 21;
    opt2.role = Utf16FlyString::from_utf8("option"sv);
    opt2.name = "Same"_string;
    nodes.append(move(opt2));

    auto snap = WebView::TerminalAgentServer::build_accessibility_snapshot(nodes, true);
    EXPECT_EQ(snap.refs.size(), 4u);
    if (snap.refs.size() != 4u)
        return;

    // e1 = select1 (id 10), e2 = opt1 (id 11), e3 = select2 (id 20), e4 = opt2 (id 22)
    EXPECT_EQ(snap.refs[1].node_id, 11);
    EXPECT(snap.refs[1].ancestor_node_ids.contains_slow(10));
    EXPECT(!snap.refs[1].ancestor_node_ids.contains_slow(20));

    EXPECT_EQ(snap.refs[3].node_id, 22);
    EXPECT(snap.refs[3].ancestor_node_ids.contains_slow(20));
    EXPECT(snap.refs[3].ancestor_node_ids.contains_slow(21));
    EXPECT(!snap.refs[3].ancestor_node_ids.contains_slow(10));
}

TEST_CASE(native_text_control_outer_html_detection)
{
    EXPECT(WebView::TerminalAgentServer::is_native_text_control_outer_html("<input type=\"text\" value=\"hi\">"sv));
    EXPECT(WebView::TerminalAgentServer::is_native_text_control_outer_html("  <INPUT/>"sv));
    EXPECT(WebView::TerminalAgentServer::is_native_text_control_outer_html("<textarea rows=\"4\">hello</textarea>"sv));
    EXPECT(WebView::TerminalAgentServer::is_native_text_control_outer_html("<TEXTAREA>x</TEXTAREA>"sv));
    EXPECT(!WebView::TerminalAgentServer::is_native_text_control_outer_html("<div contenteditable=\"true\" role=\"textbox\">hi</div>"sv));
    EXPECT(!WebView::TerminalAgentServer::is_native_text_control_outer_html("<inputgroup><input></inputgroup>"sv));
    EXPECT(!WebView::TerminalAgentServer::is_native_text_control_outer_html("<textarea-wrapper></textarea-wrapper>"sv));
    EXPECT(!WebView::TerminalAgentServer::is_native_text_control_outer_html(""sv));
}
