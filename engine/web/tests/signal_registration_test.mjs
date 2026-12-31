//
// signal_registration_test.mjs — the Signal theme family registered through
// the Part 01 widget-registration seam (Mission 13, Part 02).
//
// These checks drive the real widget-registry.js: the Signal family offers the
// composer presentation through the seam, a page defaulting to Signal resolves
// its composer to the registered Signal constructor, and every other widget a
// Signal page composes falls back to Classic observably — never a silent
// substitution between unrelated widget types (Design §3.3). Classic remains
// the named base theme and its presentations are unchanged.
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

function loadRegistry()
{
    const dom = createDom();
    const context = vm.createContext({ document: dom.document, window: dom.window });

    const loaded = vm.runInContext(
        readFileSync(path.join(scriptDirectory, "widget-registry.js"), "utf8")
        + "\nglobalThis.loaded = { CLASSIC_THEME, widgetRegistry, selectedTheme, resolvePresentation, buildPageWidgets };",
        context,
        { filename: "widget-registry.js" });

    return { loaded, context, dom };
}

function createHarness(context, widgetNames)
{
    for (const name of widgetNames)
        vm.runInContext(
            "globalThis." + name + " = function(app) { return { mount() {}, refresh() {} }; };",
            context);

    const notices = [];

    const app =
    {
        widgets: {},
        notice(message) { notices.push(message); }
    };

    return { app, notices };
}

test("the Signal family is registered and offers the Signal composer presentation", () =>
{
    const { loaded } = loadRegistry();

    assert.ok(loaded.widgetRegistry.families.signal !== undefined,
        "the Signal family is registered");
    assert.equal(loaded.widgetRegistry.families.signal.composer_signal, "composer",
        "the Signal family offers the Signal composer presentation");
    assert.equal(loaded.widgetRegistry.widgets.signal.composer_signal, "initSignalComposer",
        "the Signal family's composer resolves to the Signal constructor");
    assert.equal(loaded.widgetRegistry.families.signal.composer, undefined,
        "the Signal family does not substitute the Classic composer widget name");
});

test("Classic remains the named base theme with unchanged presentations", () =>
{
    const { loaded } = loadRegistry();

    assert.equal(loaded.CLASSIC_THEME, "classic");
    assert.equal(loaded.selectedTheme(), "classic",
        "the standalone page's default theme remains Classic");
    assert.equal(loaded.widgetRegistry.widgets.classic.composer, "initComposer",
        "the Classic composer presentation is unchanged");
});

test("a Signal page resolves its composer_signal to the registered Signal constructor", () =>
{
    const { loaded, context } = loadRegistry();
    const { app, notices } = createHarness(context, ["initSignalComposer"]);

    const page =
    {
        name: "signal-page",
        theme: "signal",
        widgets: [{ name: "composer_signal", body: "composer-signal-body" }]
    };

    const widgets = loaded.buildPageWidgets(app, page);

    assert.ok(widgets.composer_signal !== undefined, "the Signal composer is composed");
    assert.equal(notices.length, 0, "the Signal composer resolves without a fallback notice");
});

test("a Signal page falls back to Classic observably for widgets Signal does not offer", () =>
{
    const { loaded, context } = loadRegistry();
    const { app, notices } = createHarness(context, ["initSignalComposer", "initConversation"]);

    // A Signal page that also composes conversation: Signal offers no
    // conversation presentation, so Classic is used and the fallback stated.
    const page =
    {
        name: "mixed-page",
        theme: "signal",
        widgets:
        [
            { name: "composer_signal", body: "composer-signal-body" },
            { name: "conversation", body: "conversation-body" }
        ]
    };

    const widgets = loaded.buildPageWidgets(app, page);

    assert.ok(widgets.composer_signal !== undefined, "the Signal composer is composed");
    assert.ok(widgets.conversation !== undefined, "the Classic conversation fallback is composed");
    assert.equal(notices.length, 1);
    assert.match(notices[0], /falling back to classic/,
        "the Classic fallback for conversation is observable");
});

test("the Signal family's resolvePresentation reports the registered constructor", () =>
{
    const { loaded } = loadRegistry();

    const presentation = loaded.resolvePresentation("composer_signal", { theme: "signal" });

    assert.equal(presentation.widget, "initSignalComposer",
        "the Signal composer resolves to its registered constructor");
    assert.equal(presentation.fallback, false,
        "the Signal composer resolves without fallback");
    assert.equal(presentation.theme, "signal");
});