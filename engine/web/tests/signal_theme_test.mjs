//
// signal_theme_test.mjs — the Signal theme family token set (Mission 13,
// Part 02, Design §3.2).
//
// These checks read the real theme-signal.css: the Signal tokens are scoped
// to the page's theme family class rather than unscoped document globals, and
// carry the palette recorded in Signal_Integrity_Design.md §3.2 with the
// structural 2 px / control 1 px border widths, compact spacing and restrained
// corners. The composer geometry consumes these tokens; no arbitrary colour
// literals are duplicated in widget code.
//
// Run with: npm run test:web
//

import test from "node:test";
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const webRoot = fileURLToPath(new URL("..", import.meta.url));

const themeSource = readFileSync(path.join(webRoot, "css", "theme-signal.css"), "utf8");

test("the Signal token set is scoped to the theme family class", () =>
{
    // The tokens are scoped to the page's theme family, not unscoped
    // document globals: a mixed-theme page keeps both families.
    assert.match(themeSource, /body\.theme-signal/,
        "the Signal token set is scoped to the theme family class");
});

test("the Signal tokens carry the Design §3.2 palette", () =>
{
    const expected =
    {
        "--signal-surface": "#171924",
        "--signal-raised": "#1B1E2B",
        "--signal-history": "#12141D",
        "--signal-text": "#E2E7F0",
        "--signal-text-muted": "#99A2B6",
        "--signal-border": "#434457",
        "--signal-accent": "#A299F9",
        "--signal-success": "#75D7B0",
        "--signal-failure": "#E06767"
    };

    for (const [token, value] of Object.entries(expected))
        assert.match(themeSource,
            new RegExp(token.replace(/-/g, "\\-") + ":\\s*" + value.replace(/#/g, "\\#") + ";"),
            "the Signal token " + token + " carries the recorded palette value " + value);
});

test("the Signal geometry tokens carry the approved border, spacing and corner values", () =>
{
    // Structural borders 2 px, control/chip borders 1 px.
    assert.match(themeSource, /--signal-border-width:\s*2px;/,
        "the structural border width is 2 px");
    assert.match(themeSource, /--signal-control-border-width:\s*1px;/,
        "the control/chip border width is 1 px");

    // Compact 4–6 px spacing and restrained 3–6 px corners.
    assert.match(themeSource, /--signal-gap:\s*[456]px;/,
        "the spacing is compact, predominantly 4–6 px");
    assert.match(themeSource, /--signal-radius:\s*[3456]px;/,
        "the corner radius is restrained, approximately 3–6 px");
    assert.match(themeSource, /--signal-radius-small:\s*[3456]px;/,
        "the small corner radius is restrained, approximately 3–6 px");
});

test("the Signal stylesheet declares no decorative left accent rule", () =>
{
    // No decorative left accent in the composer (Spec §1.1): the stylesheet
    // carries no left-border or left-accent decoration for the composer.
    assert.ok(!/border-left\s*:/.test(themeSource),
        "no decorative left accent is declared in the Signal stylesheet");
});