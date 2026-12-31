//
// theme_registration_test.mjs — the widget registration and presentation
// selection seam (Mission 13, Part 01).
//
// These checks drive the real widget-registry.js script: the Classic theme
// family is the named base theme, the page composes its widgets through the
// registry in the preserved construction order, a per-instance selection
// overrides the page default, and a missing family presentation falls back to
// Classic observably — never a silent substitution between unrelated widget
// types. The app.widgets contract is unchanged: every composed widget is
// assigned by name and the page's construction order is preserved.
//
// The registry resolves widget constructors through the script's global scope
// (globalThis), exactly as the page loads each widget script into one shared
// global scope. The harness therefore installs each constructor into the same
// vm context the registry runs in.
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

// Load the real registry script into one vm context and hand back the bindings
// it declares together with the context, so the harness can install widget
// constructors into the same global scope the registry reads.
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

// Install a constructor for each widget name into the registry's script scope,
// and return a stub app whose notices are recorded.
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

test("the Classic theme family is the named base theme", () =>
{
    const { loaded } = loadRegistry();

    assert.equal(loaded.CLASSIC_THEME, "classic");
    assert.ok(loaded.widgetRegistry.families.classic !== undefined,
        "the Classic family is registered");
    assert.equal(loaded.selectedTheme(), "classic",
        "the standalone page's default theme is Classic");
});

test("the page composition preserves the previous construction order and the app.widgets contract", () =>
{
    const { loaded, context } = loadRegistry();

    // Every composed widget name needs a constructor installed in the registry's
    // script scope. The page now also composes composer_signal (the Signal
    // composer coexisting with Classic); its constructor is installed too.
    const widgetNames = Object.values(loaded.widgetRegistry.widgets.classic);
    widgetNames.push("initSignalComposer");
    const { app } = createHarness(context, widgetNames);

    app.widgets = loaded.buildPageWidgets(app);

    const composed = loaded.widgetRegistry.page.widgets.map((entry) => entry.name);
    const keys = Object.keys(app.widgets);

    assert.equal(keys.length, composed.length, "the composition count is preserved");
    for (let index = 0; index < composed.length; ++index)
        assert.equal(keys[index], composed[index],
            "the widget is composed in the page's order at position " + index + ": " + composed[index]);

    for (const name of composed)
        assert.equal(typeof app.widgets[name].mount, "function",
            "the widget keeps the mount contract: " + name);

    // The page composes exactly the widgets the canvas panels present.
    assert.equal(composed.length, loaded.widgetRegistry.page.widgets.length);
    assert.ok(composed.includes("composer"), "the old Classic composer remains composed");
    assert.ok(composed.includes("composer_signal"), "the Signal composer is composed alongside it");
    assert.ok(composed.includes("conversation"), "the conversation widget remains composed");
});

test("the page default theme selection resolves each Classic-composed widget through Classic", () =>
{
    const { loaded } = loadRegistry();

    // Every composition entry without its own per-instance theme resolves
    // through the page default (Classic). The composer_signal entry carries
    // its own Signal selection and is asserted separately below.
    for (const entry of loaded.widgetRegistry.page.widgets)
    {
        if (entry.theme !== undefined)
            continue;

        const presentation = loaded.resolvePresentation(entry.name);

        assert.equal(presentation.theme, "classic");
        assert.equal(presentation.fallback, false);
        assert.equal(presentation.missing, undefined);
        assert.equal(presentation.widget,
            loaded.widgetRegistry.widgets.classic[entry.name],
            "the presentation resolves to the registered Classic widget: " + entry.name);
    }

    // The per-instance Signal selection resolves the Signal composer without
    // fallback, while the Classic composer widget name still resolves to
    // Classic — the two composers coexist without substitution.
    const signalComposer = loaded.resolvePresentation("composer_signal", { theme: "signal" });
    assert.equal(signalComposer.widget, "initSignalComposer");
    assert.equal(signalComposer.fallback, false);
    assert.equal(signalComposer.theme, "signal");

    const classicComposer = loaded.resolvePresentation("composer");
    assert.equal(classicComposer.widget, "initComposer");
    assert.equal(classicComposer.theme, "classic");
});

test("a missing family presentation falls back to Classic observably", () =>
{
    const { loaded } = loadRegistry();

    // A theme family that offers no presentation for the widget: the selection
    // falls back to Classic and states the fallback, never silently substituting.
    // A theme family that offers no presentation for the widget: the selection
    // falls back to Classic and states the fallback, never silently substituting.
    // "signal" now offers the composer (Part 02), so a family genuinely absent
    // from the composer is used to exercise the fallback.
    const presentation = loaded.resolvePresentation("composer", { theme: "absent-family" });

    assert.equal(presentation.fallback, true);
    assert.equal(presentation.theme, "classic");
    assert.equal(presentation.requested, "absent-family");
    assert.equal(presentation.widget, "initComposer",
        "the fallback presentation is the registered Classic widget");

    // A widget no family offers at all is reported as missing, never invented.
    const unknown = loaded.resolvePresentation("nonexistent_widget");

    assert.equal(unknown.missing, true);
    assert.equal(unknown.widget, null);
});

test("buildPageWidgets reports a missing presentation instead of dropping it silently", () =>
{
    const { loaded, context } = loadRegistry();
    const { app, notices } = createHarness(context, []);

    // A page whose composition names a widget no family offers.
    const page =
    {
        name: "test-page",
        theme: "classic",
        widgets: [{ name: "nonexistent_widget", body: "x-body" }]
    };

    const widgets = loaded.buildPageWidgets(app, page);

    assert.deepEqual(Object.keys(widgets), [], "the missing widget is not invented");
    assert.equal(notices.length, 1);
    assert.match(notices[0], /no registered presentation/,
        "the missing presentation is reported observably");
});

test("buildPageWidgets reports an observable Classic fallback for a missing family presentation", () =>
{
    const { loaded, context } = loadRegistry();
    const { app, notices } = createHarness(context, ["initComposer"]);

    // A page defaulting to a family that offers nothing for the composer: the
    // Classic fallback is used and the fallback is stated. "signal" now offers
    // the composer (Part 02), so a genuinely absent family is used.
    const page =
    {
        name: "test-page",
        theme: "absent-family",
        widgets: [{ name: "composer", body: "composer-body" }]
    };

    const widgets = loaded.buildPageWidgets(app, page);

    assert.ok(widgets.composer !== undefined, "the Classic fallback presentation is composed");
    assert.equal(notices.length, 1);
    assert.match(notices[0], /falling back to classic/,
        "the fallback is observable to developers");
});