//
// markdown_render_test.mjs — the safe Markdown rendering facility (Mission 13,
// Part 02, decision D2).
//
// These checks drive the real markdown.js module against the dom-shim: ordinary
// Markdown is rendered into escaped text-node DOM, raw HTML and script content
// are displayed as literal escaped text and never executed, and the source is
// never altered. Rendering is display-only — the exact original Markdown is
// what a submission transmits.
//
// Run with: npm run test:web
//

import test from "node:test";
import assert from "node:assert/strict";
import vm from "node:vm";
import { readFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

import { createDom } from "./dom-shim.mjs";

const scriptDirectory = path.join(fileURLToPath(new URL("..", import.meta.url)), "js");

// Load the real markdown.js into one vm context with the shim document, and
// hand back the module bindings and a fresh container factory.
function loadMarkdown()
{
    const dom = createDom();
    const context = vm.createContext({ document: dom.document, window: dom.window });

    vm.runInContext(readFileSync(path.join(scriptDirectory, "markdown.js"), "utf8"), context,
                    { filename: "markdown.js" });

    vm.runInContext("globalThis.loaded = { renderMarkdown };", context);

    const container = () => dom.document.createElement("div");

    return { renderMarkdown: context.loaded.renderMarkdown, container };
}

test("ordinary Markdown renders paragraphs, emphasis, strong, code and headings", () =>
{
    const { renderMarkdown, container } = loadMarkdown();
    const target = container();

    renderMarkdown("**bold** and *emphasis* with `code`\n# Heading\n- list item", target);

    // The paragraph carries strong, emphasis and inline code as real elements.
    const paragraph = target.querySelector(".markdown-paragraph");
    assert.ok(paragraph !== null, "a paragraph is rendered");
    assert.ok(paragraph.querySelector("strong") !== null, "strong is rendered");
    assert.ok(paragraph.querySelector("em") !== null, "emphasis is rendered");
    assert.ok(paragraph.querySelector("code") !== null, "inline code is rendered");

    // The heading is rendered as a heading element carrying its text.
    const heading = target.querySelector(".markdown-heading");
    assert.ok(heading !== null, "a heading is rendered");
    assert.equal(heading.textContent, "Heading");

    // The list item is rendered as a list item element.
    const listItem = target.querySelector(".markdown-list-item");
    assert.ok(listItem !== null, "a list item is rendered");
    assert.equal(listItem.textContent, "list item");
});

test("a fenced code block renders as one preserved code element", () =>
{
    const { renderMarkdown, container } = loadMarkdown();
    const target = container();

    renderMarkdown("```\nline one\nline two\n```", target);

    const block = target.querySelector(".markdown-code-block");
    assert.ok(block !== null, "the fenced block is rendered");
    assert.equal(block.textContent, "line one\nline two",
        "the code block preserves its line endings exactly");
});

test("an unterminated code fence is rendered, never lost", () =>
{
    const { renderMarkdown, container } = loadMarkdown();
    const target = container();

    renderMarkdown("```\nunclosed code", target);

    const block = target.querySelector(".markdown-code-block");
    assert.ok(block !== null, "the unterminated fence is rendered");
    assert.equal(block.textContent, "unclosed code");
});

test("raw HTML and script content are escaped as literal text, never executed", () =>
{
    const { renderMarkdown, container } = loadMarkdown();
    const target = container();

    renderMarkdown("<script>alert('xss')</script><b>bold tag</b>", target);

    // No script or HTML element is ever created from the source: every
    // dangerous character is escaped into text nodes.
    assert.equal(target.querySelector("script"), null,
        "no script element is created from untrusted content");
    assert.equal(target.querySelector("b"), null,
        "no HTML element is created from untrusted content");

    // The dangerous content is present only as literal escaped text.
    assert.match(target.textContent, /<script>alert\('xss'\)<\/script>/,
        "the script source is displayed as literal escaped text");
    assert.match(target.textContent, /<b>bold tag<\/b>/,
        "the HTML source is displayed as literal escaped text");
});

test("rendering never alters the operator's source", () =>
{
    const { renderMarkdown, container } = loadMarkdown();
    const source = "**mission** text with `code` and a <script> tag";
    const target = container();

    renderMarkdown(source, target);

    // The source string is unchanged: rendering is display-only and the exact
    // original Markdown is what a submission transmits.
    assert.equal(source, "**mission** text with `code` and a <script> tag");

    // Re-rendering replaces existing content without accumulating stale nodes.
    renderMarkdown("second source", target);
    assert.equal(target.textContent.includes("mission"), false,
        "a re-render replaces the previous content, never accumulates it");
});

test("empty and whitespace-only source render to an empty container", () =>
{
    const { renderMarkdown, container } = loadMarkdown();
    const target = container();

    renderMarkdown("", target);
    assert.equal(target.textContent, "", "an empty source renders nothing");

    renderMarkdown("   \n  \n", target);
    assert.equal(target.textContent, "", "a whitespace-only source renders nothing");
});