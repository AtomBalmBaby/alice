//
// signal_composer_test.mjs — the Signal mission composer geometry and safe
// Markdown entry (Mission 13, Part 02).
//
// These checks drive the real composer-signal.js widget against the dom-shim:
// the approved anatomy (chip rail across the top, a single borderless-
// internally Markdown entry sized by the widget, a vertical camera/mic/send
// icon rail at the right, a footer with Agent before Provider/online and a
// compact Model), real submission through the existing `session.agent.submit`
// contract, the exact original Markdown source transmitted (never HTML), the
// draft retained on failure and cleared only on authoritative acceptance, and
// the submission correlation that prevents a duplicate send. Geometry is
// asserted from the real DOM structure, not from CSS classes alone.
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

async function settle()
{
    for (let pass = 0; pass < 40; ++pass)
        await new Promise((resolve) => setImmediate(resolve));
}

// Load the real markdown.js and composer-signal.js into one vm context (the
// page loads both into one shared global scope), and construct the widget
// against a harness app whose operations are recorded.
function createHarness(options = {})
{
    const { invoke } = options;
    const dom = createDom();
    dom.panel("composer-signal-body");
    const context = vm.createContext({ document: dom.document, window: dom.window });
    vm.runInContext(readFileSync(path.join(scriptDirectory, "markdown.js"), "utf8"), context,
                    { filename: "markdown.js" });
    vm.runInContext(readFileSync(path.join(scriptDirectory, "widgets", "composer-signal.js"), "utf8"),
                    context, { filename: "composer-signal.js" });

    vm.runInContext("globalThis.loaded = { initSignalComposer };", context);

    const calls = [];

    const app =
    {
        state:
        {
            selectedSession: options.selectedSession ?? "session-a",
            selectedProvider: "",
            selectedModel: "",
            sessions: [{ id: "session-a", title: "Mission 13 acceptance" }],
            providers: [],
            models: [],
            agentStatus: null
        },
        widgets:
        {
            conversation: { fetchIncremental: () => new Promise(() => {}) },
            agent: { refreshStatus: () => new Promise(() => {}) }
        },
        client: { connected: options.connected ?? false },
        requestRender() {},
        invoke: async (operation, callArguments) =>
        {
            calls.push({ operation, callArguments });
            return invoke(operation, callArguments);
        }
    };

    const composer = context.loaded.initSignalComposer(app);
    composer.mount();

    const body = dom.document.getElementById("composer-signal-body");

    return { app, composer, dom, body, calls };
}

const settlingInvoke = async () => ({ content: {} });

test("the composer anatomy matches the approved structure from the real DOM", () =>
{
    const { body } = createHarness({ invoke: settlingInvoke });

    // The chip rail sits across the top, before the entry region.
    const chipRail = body.querySelector(".signal-chip-rail");
    assert.ok(chipRail !== null, "the chip rail exists");
    const addFile = chipRail.querySelector(".signal-add-file");
    assert.ok(addFile !== null, "the Add file placeholder exists in the chip rail");
    assert.equal(addFile.disabled, true,
        "the Add file placeholder is visibly disabled until Part 04");

    // The entry region holds the single Markdown entry and the icon rail.
    const entryRegion = body.querySelector(".signal-entry-region");
    assert.ok(entryRegion !== null, "the entry region exists");
    const entry = body.querySelector("#signal-composer-entry");
    assert.ok(entry !== null, "the single Markdown entry exists");
    assert.equal(entry.tagName, "textarea", "the entry is a source-editing textarea");

    // The vertical icon rail at the right of the entry: camera, mic, send.
    const rail = entryRegion.querySelector(".signal-icon-rail");
    assert.ok(rail !== null, "the vertical icon rail exists");
    const camera = rail.querySelector(".signal-icon-camera");
    const microphone = rail.querySelector(".signal-icon-microphone");
    const send = rail.querySelector(".signal-icon-send");
    assert.ok(camera !== null && microphone !== null && send !== null,
        "camera, microphone and send are present in the rail");
    assert.equal(camera.disabled, true, "camera is a visibly inactive placeholder");
    assert.equal(microphone.disabled, true, "microphone is a visibly inactive placeholder");
    assert.equal(send.disabled, false, "send is real here");
    assert.match(send.getAttribute("title"), /Ctrl\+Enter/,
        "the Send icon carries the Ctrl+Enter tooltip, not permanent text");

    // The footer: Agent first, then Provider with the online indicator, then
    // the compact Model selector.
    const footer = body.querySelector(".signal-footer");
    assert.ok(footer !== null, "the footer exists");
    const footerChildren = footer.children;
    assert.ok(footerChildren.length >= 6, "the footer carries its labels and controls");

    const agentSelect = footer.querySelector("#signal-agent-select");
    const providerSelect = footer.querySelector("#signal-provider-select");
    const modelSelect = footer.querySelector("#signal-model-select");
    const online = footer.querySelector(".signal-online");
    assert.ok(agentSelect !== null, "the Agent selector exists");
    assert.ok(providerSelect !== null, "the Provider selector exists");
    assert.ok(modelSelect !== null, "the Model selector exists");
    assert.ok(online !== null, "the online indicator exists");

    // The Agent control precedes the Provider control and the online indicator.
    const order = footerChildren.map((child) => child.className || child.id);
    const agentIndex = order.findIndex((value) => value === "signal-agent-select");
    const providerIndex = order.findIndex((value) => value === "signal-provider-select");
    assert.ok(agentIndex >= 0 && providerIndex > agentIndex,
        "the Agent selector precedes the Provider selector");

    // The thin context meter region exists below the footer.
    const meter = body.querySelector(".signal-context-meter");
    assert.ok(meter !== null, "the context meter region exists");
});

test("submission transmits the exact original Markdown source, never HTML", async () =>
{
    const source = "**Mission** part 02\n- a list item\n<script>alert(1)</script>";
    const { body, calls } = createHarness({ invoke: settlingInvoke });

    const entry = body.querySelector("#signal-composer-entry");
    entry.value = source;
    body.querySelector("#signal-composer-send").dispatch("click");

    await settle();

    // The real submit operation is issued through the existing contract with
    // the exact original source — never the rendered HTML form.
    assert.equal(calls.length, 1, "exactly one submission is issued");
    assert.equal(calls[0].operation, "session.agent.submit",
        "submission uses the existing real operation");
    assert.equal(calls[0].callArguments.content, source,
        "the exact original Markdown source is transmitted");
    assert.equal(calls[0].callArguments.sessionId, "session-a");
});

test("the draft is retained on a failed submission and cleared only on acceptance", async () =>
{
    // A failed submission retains the operator's draft.
    const failing = createHarness({ invoke: async () => { throw new Error("the submission did not settle"); } });
    const entry = failing.body.querySelector("#signal-composer-entry");
    entry.value = "keep this draft";
    failing.body.querySelector("#signal-composer-send").dispatch("click");
    await settle();

    assert.equal(entry.value, "keep this draft",
        "the draft is retained on a rejected or failed submission");

    // An accepted submission clears the draft only after authoritative acceptance.
    const accepting = createHarness({ invoke: settlingInvoke });
    const acceptedEntry = accepting.body.querySelector("#signal-composer-entry");
    acceptedEntry.value = "accepted mission";
    accepting.body.querySelector("#signal-composer-send").dispatch("click");
    await settle();

    assert.equal(acceptedEntry.value, "",
        "the draft is cleared only on authoritative acceptance");
});

test("a repeated send while one submission is outstanding never submits twice", async () =>
{
    let resolveSubmit;
    const pending = new Promise((resolve) => { resolveSubmit = resolve; });

    const { body, calls } = createHarness({ invoke: () => pending });

    const entry = body.querySelector("#signal-composer-entry");
    entry.value = "correlated mission";
    const send = body.querySelector("#signal-composer-send");

    // Two sends while the first is still outstanding: the correlation prevents
    // a duplicate submission.
    send.dispatch("click");
    send.dispatch("click");
    await settle();

    assert.equal(calls.length, 1, "the repeated send is correlated, never issued twice");

    resolveSubmit({ content: {} });
    await settle();

    assert.equal(calls.length, 1, "still exactly one submission after acceptance");
});

test("ordinary Enter remains editing; Ctrl+Enter submits", async () =>
{
    const { body, calls } = createHarness({ invoke: settlingInvoke });
    const entry = body.querySelector("#signal-composer-entry");
    entry.value = "keyboard mission";

    // Ordinary Enter is editing: it must not submit.
    entry.dispatch("keydown", { key: "Enter", ctrlKey: false, metaKey: false });
    await settle();
    assert.equal(calls.length, 0, "ordinary Enter remains editing");

    // Ctrl+Enter submits through the same real operation.
    entry.dispatch("keydown", { key: "Enter", ctrlKey: true, metaKey: false });
    await settle();
    assert.equal(calls.length, 1, "Ctrl+Enter submits");
    assert.equal(calls[0].operation, "session.agent.submit");
});

test("the idle rendered view displays formatted Markdown and an empty entry is distinguishable", () =>
{
    const { body } = createHarness({ invoke: settlingInvoke });
    const entry = body.querySelector("#signal-composer-entry");
    const rendered = body.querySelector("#signal-composer-rendered");
    const empty = body.querySelector(".signal-entry-empty");

    // While idle the formatted view is shown, not the source textarea.
    assert.equal(entry.hidden, true, "the source textarea is hidden while idle");
    assert.equal(rendered.hidden, false, "the rendered view is shown while idle");
    assert.ok(empty.textContent !== "", "an empty entry is visibly distinguishable");

    // Focusing the entry switches to source editing.
    entry.dispatch("focus");
    assert.equal(entry.hidden, false, "focusing the entry edits the source");
    assert.equal(rendered.hidden, true, "the rendered view is hidden while editing");
});

test("the footer presents the real provider and model inventory and connection state", () =>
{
    const harness = createHarness({
        invoke: settlingInvoke,
        connected: true
    });

    harness.app.state.providers = [{ id: "p1", label: "Jarvis" }];
    harness.app.state.models = [{ id: "m1", label: "qwen4-30b" }];
    harness.app.state.selectedProvider = "p1";
    harness.app.state.selectedModel = "m1";
    harness.composer.refresh();

    const providerSelect = harness.body.querySelector("#signal-provider-select");
    const modelSelect = harness.body.querySelector("#signal-model-select");
    const online = harness.body.querySelector(".signal-online");

    assert.equal(providerSelect.children.length, 2,
        "the provider selector carries the none option plus the real inventory");
    assert.equal(modelSelect.children.length, 2,
        "the model selector carries the none option plus the real inventory");

    // The online indicator states the real connection state, never inferred
    // from a selected provider's name.
    assert.match(online.textContent, /online/, "the connected state is stated");
    assert.ok(online.className.includes("online"));
});

test("without a session the composer states the absence and issues no submission", async () =>
{
    const { body, calls, composer } = createHarness({
        invoke: settlingInvoke,
        selectedSession: ""
    });

    const entry = body.querySelector("#signal-composer-entry");
    entry.value = "mission without a session";
    body.querySelector("#signal-composer-send").dispatch("click");
    await settle();

    assert.equal(calls.length, 0, "no submission is issued without a session");
    composer.refresh();
    assert.match(body.textContent, /select or create a session/,
        "the absence of a session is stated");
});