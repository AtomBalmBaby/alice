//
// classic_layout_compatibility_test.mjs — the persisted Classic layout and
// session preferences remain compatible (Mission 13, Part 01).
//
// The registration seam and the Classic theme scoping must not change the
// interface preferences the browser persists: the canvas layout key
// (alice-web-layout) and the selected-session key (alice-web-selected-session)
// keep their exact names, their default arrangement, and their load/save
// semantics. These checks read the real app.js source and drive the real
// theme-classic.css token set, asserting the compatibility guarantee directly.
//
// Run with: npm run test:web
//

import test from "node:test";
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const webRoot = fileURLToPath(new URL("..", import.meta.url));

const appSource = readFileSync(path.join(webRoot, "js", "app.js"), "utf8");

test("the persisted layout key and default arrangement are unchanged", () =>
{
    // The layout preference key keeps its exact name.
    assert.match(appSource, /const LAYOUT_STORAGE_KEY = "alice-web-layout";/,
        "the canvas layout preference key is unchanged");

    // The selected-session preference key keeps its exact name.
    assert.match(appSource, /const SESSION_STORAGE_KEY = "alice-web-selected-session";/,
        "the selected-session preference key is unchanged");

    // The default canvas arrangement is unchanged: every panel keeps its
    // previous default position and size.
    const layout = /const DEFAULT_LAYOUT\s*=\s*\{([\s\S]*?)\n\};/.exec(appSource);

    assert.ok(layout !== null, "the default canvas layout is declared");

    // The arrangement is read from the source, not recreated: the same panels
    // and the same geometry the interface persisted before the seam.
    assert.match(layout[1], /providers: \{ x: 12, y: 12, width: 340, height: 280 \}/);
    assert.match(layout[1], /sessions: \{ x: 364, y: 12, width: 340, height: 280 \}/);
    assert.match(layout[1], /conversation: \{ x: 12, y: 304, width: 692, height: 430 \}/);
    assert.match(layout[1], /composer: \{ x: 12, y: 746, width: 692, height: 190 \}/);
    assert.match(layout[1], /flextool: \{ x: 716, y: 948, width: 330, height: 320 \}/);
    assert.match(layout[1], /projects: \{ x: 12, y: 1268, width: 692, height: 240 \}/);
});

test("the layout load and save semantics are unchanged", () =>
{
    // A stored layout is parsed and honoured; a corrupt preference is discarded,
    // never accommodated. The save writes every panel by its data-panel name.
    assert.match(appSource, /window\.localStorage\.getItem\(LAYOUT_STORAGE_KEY\)/,
        "the layout is read from its persisted preference key");
    assert.match(appSource, /window\.localStorage\.setItem\(LAYOUT_STORAGE_KEY, JSON\.stringify\(layout\)\)/,
        "the layout is saved to its persisted preference key");
    assert.match(appSource, /panel\.dataset\.panel/,
        "the layout is keyed by the panel's data-panel name");

    // The selected-session preference is stored and removed by the same keys.
    assert.match(appSource, /window\.localStorage\.setItem\(SESSION_STORAGE_KEY, sessionId\)/);
    assert.match(appSource, /window\.localStorage\.removeItem\(SESSION_STORAGE_KEY\)/);
});

test("the Classic theme token set carries the interface's actual colours", () =>
{
    const themeSource = readFileSync(path.join(webRoot, "css", "theme-classic.css"), "utf8");

    // The Classic tokens are scoped to the page's theme family, not unscoped
    // document globals, and carry the interface's actual current colours.
    assert.match(themeSource, /body\.theme-classic/,
        "the Classic token set is scoped to the theme family class");

    const expected =
    {
        "--bg": "#14161a",
        "--panel": "#1d2127",
        "--panel-border": "#2c333d",
        "--text": "#d7dde4",
        "--text-dim": "#8a93a0",
        "--accent": "#4f8eda",
        "--reasoning": "#9a7fd0",
        "--response": "#d7dde4",
        "--tool-call": "#d9a441",
        "--tool-result": "#6fbf8f",
        "--error": "#e06767"
    };

    for (const [token, value] of Object.entries(expected))
        assert.match(themeSource, new RegExp(token.replace(/-/g, "\\-") + ":\\s*" + value.replace(/#/g, "\\#") + ";"),
            "the Classic token " + token + " carries the interface's actual colour " + value);

    // The monospace stack is carried unchanged.
    assert.match(themeSource, /--mono: "SFMono-Regular", Consolas, "Liberation Mono", Menlo, monospace;/,
        "the monospace stack is unchanged");
});

test("the base stylesheet still defines the same token values for the page", () =>
{
    const styleSource = readFileSync(path.join(webRoot, "css", "style.css"), "utf8");

    // The base stylesheet's :root token set is unchanged, so the rendered
    // appearance is identical: the theme scoping adds the family scope without
    // altering any colour the interface already used.
    assert.match(styleSource, /--bg: #14161a;/);
    assert.match(styleSource, /--panel: #1d2127;/);
    assert.match(styleSource, /--accent: #4f8eda;/);
    assert.match(styleSource, /--tool-result: #6fbf8f;/);
    assert.match(styleSource, /--error: #e06767;/);
});