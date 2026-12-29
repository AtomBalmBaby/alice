//
// context_workbench_controls_test.mjs — functional acceptance of the context
// workbench controls (context policy interface hotfix).
// The real context.js script is loaded in the DOM shim and the controls are
// actually operated: the retention-mode dropdown, the composable strategy
// checkboxes and the explicit Promote candidate promotion control. Rendering
// the existence of a control is not acceptance of its functionality: every
// test verifies the engine invocation the control produces, the policy
// identity presented, the candidate revision and the returned accounting.
//

import test from "node:test";
import assert from "node:assert/strict";
import vm from "node:vm";
import { readFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

import { createDom } from "./dom-shim.mjs";

const widgetDirectory = path.join(fileURLToPath(new URL("..", import.meta.url)), "js", "widgets");

function loadContext(dom, clock)
{
    const timers = [];
    const context = vm.createContext({
        document: dom.document,
        window: dom.window,
        // A controllable interval: the callback is registered, not run
        // immediately, and clearing releases it, so a hold is driven exactly
        // as the widget drives it.
        setInterval: (callback) =>
        {
            timers.push(callback);
            return timers.length;
        },
        clearInterval: (id) =>
        {
            if (id >= 1 && id <= timers.length)
                timers[id - 1] = null;
        },
        // A controllable clock, so the two-second hold completes deterministically.
        Date: class extends Date
        {
            static now() { return clock.now; }
        }
    });
    vm.runInContext(readFileSync(path.join(widgetDirectory, "context.js"), "utf8"), context, { filename: "context.js" });
    vm.runInContext("globalThis.loaded = { initContext };", context);
    return { loaded: context.loaded, timers };
}

function projection(overrides = {})
{
    return {
        sessionId: "session-a",
        revision: 3,
        kind: "active",
        consumedEstimatedTokens: 500,
        tokenEstimated: true,
        remainingHeadroom: 300,
        capacityTokens: 1000,
        generationReserveTokens: 100,
        estimateMarginTokens: 50,
        itemCount: 12,
        excludedCount: 4,
        excludedCategories: [],
        ...overrides
    };
}

function selectionPolicy(overrides = {})
{
    return {
        configuredPolicyIdentity: "retention=consolidate-overlapping window=12",
        activePolicyIdentity: "retention=consolidate-overlapping window=12",
        candidatePolicyIdentity: "retention=retain-oldest window=12",
        sourceRetentionMode: "consolidate-overlapping",
        candidateSourceRetentionMode: "retain-oldest",
        candidateExcludeSupersededFileReads: true,
        candidateExcludeRedundantToolResults: false,
        candidateExcludeRepeatedDirectoryListings: true,
        candidateExcludeObsoleteDiagnostics: false,
        candidateExcludeSettledHistoricalReasoning: true,
        candidateExcludeHistoricalSourceSnapshots: false,
        candidateExcludeConsolidatedSourceRanges: true,
        experimentalCandidatePolicyEstablished: true,
        promotionPressurePercent: 90,
        promotionChurnBound: 3,
        activeExclusions: [],
        candidateExclusions: [],
        activeConstructionCost: { established: false },
        candidateConstructionCost: { established: false },
        ...overrides
    };
}

function harness(contextValue, behavior = null)
{
    const dom = createDom();
    dom.panel("context-body");
    const invocations = [];
    const clock = { now: 0 };
    const app = {
        state: { selectedSession: "session-a", context: contextValue },
        requestRender: () =>
        {
            if (app.widgets.context !== undefined)
                app.widgets.context.refresh();
        },
                invoke: async (operation, callArguments) =>
        {
                        invocations.push({ operation, arguments: callArguments });
            if (behavior !== null)
            {
                                const result = await behavior(operation, callArguments, app);
                if (result !== undefined)
                    return result;
            }
            if (operation === "session.promote")
            {
                app.state.context = {
                    ...contextValue,
                    promotionCount: (contextValue.promotionCount ?? 0) + 1,
                    active: contextValue.candidate,
                    candidate: null
                };
                return { content: app.state.context };
            }
            if (operation === "session.context.policy")
                return { content: { recalculationRequested: true, recalculationAccepted: true } };
            return { content: app.state.context };
        }
    };
    const { loaded, timers } = loadContext(dom, clock);
    app.widgets = {};
    app.widgets.context = loaded.initContext(app);
    app.widgets.context.mount();
    app.widgets.context.refresh();
    return { dom, app, invocations, clock, timers, widget: app.widgets.context };
}

async function flush()
{
    for (let turn = 0; turn < 20; turn++)
        await Promise.resolve();
}

function controls(dom)
{
    const body = dom.byId("context-body");
    return {
        body,
        select: body.querySelector("select"),
        checkboxes: body.querySelectorAll("input").filter((input) => input.type === "checkbox"),
        promoteButton: Array.from(body.querySelectorAll("button"))
            .find((button) => /promote/i.test(button.textContent))
    };
}

function checkboxFor(controlsFound, labelText)
{
    return controlsFound.checkboxes
        .find((check) => check.parentNode?.textContent?.includes(labelText));
}

// ---------------------------------------------------------------------------
// Requirement 1: every policy change automatically requests recalculation.
// ---------------------------------------------------------------------------

test("the dropdown change applies the selected mode and requests recalculation", async () =>
{
    const contextValue = {
        active: projection(),
        candidate: projection({ kind: "candidate", revision: 4, consumedEstimatedTokens: 400 }),
        candidateStale: false,
        promotionCount: 0,
        rebuildCount: 0,
        lastConstructionFailure: "",
        selectionPolicy: selectionPolicy()
    };
    const { dom, invocations } = harness(contextValue);
    const found = controls(dom);

    found.select.value = "retain-oldest";
    found.select.dispatch("change");
    await flush();

    const policyCall = invocations.find((entry) => entry.operation === "session.context.policy");
    assert.ok(policyCall !== undefined, "the dropdown change invokes the engine policy operation");
    assert.equal(policyCall.arguments.sessionId, "session-a");
    assert.equal(policyCall.arguments.recalculate, true,
        "every policy change automatically requests candidate recalculation");
    assert.equal(policyCall.arguments.sourceRetentionMode, "retain-oldest",
        "the selected retention mode is applied");

    // The resulting state is presented: the reported candidate policy identity
    // and the requested recalculation accounting.
    const text = dom.byId("context-body").textContent;
    assert.ok(text.includes("retention=retain-oldest window=12"),
        "the reported candidate policy identity is presented exactly as the engine reported it");
    assert.ok(text.includes("candidate recalculation requested"),
        "the requested recalculation is presented truthfully");
});

test("a checkbox change applies its strategy and requests recalculation", async () =>
{
    const contextValue = {
        active: projection(),
        candidate: projection({ kind: "candidate", revision: 4, consumedEstimatedTokens: 400 }),
        candidateStale: false,
        promotionCount: 0,
        rebuildCount: 0,
        lastConstructionFailure: "",
        selectionPolicy: selectionPolicy()
    };
    const { dom, invocations } = harness(contextValue);
    const found = controls(dom);

    const duplicate = checkboxFor(found, "Duplicate tool results");
    assert.ok(duplicate !== undefined, "the duplicate tool-result strategy has its own control");
    duplicate.checked = true;
    duplicate.dispatch("change");
    await flush();

    const policyCall = invocations.find((entry) => entry.operation === "session.context.policy");
    assert.ok(policyCall !== undefined, "the checkbox change invokes the engine policy operation");
    assert.equal(policyCall.arguments.recalculate, true,
        "every policy change automatically requests candidate recalculation");
    assert.equal(policyCall.arguments.excludeRedundantToolResults, true,
        "the toggled strategy is applied exactly as the operator chose it");
});

test("a single control change carries only the operator's chosen setting", async () =>
{
    const contextValue =
{
        active: projection(),
        candidate: projection({ kind: "candidate", revision: 4, consumedEstimatedTokens: 400 }),
        candidateStale: false,
        promotionCount: 0,
        rebuildCount: 0,
        lastConstructionFailure: "",
        selectionPolicy: selectionPolicy()
    };
    const { dom, invocations } = harness(contextValue);
    const found = controls(dom);

    found.select.value = "retain-oldest";
    found.select.dispatch("change");
    await flush();

    const policyCall = invocations.find((entry) => entry.operation === "session.context.policy");
    assert.ok(policyCall !== undefined, "the control change invokes the engine policy operation");
    assert.equal(policyCall.arguments.recalculate, true,
        "recalculation is requested independently of whether any setting changed");
    assert.equal(policyCall.arguments.sourceRetentionMode, "retain-oldest",
        "the selected retention mode is applied");
    assert.ok(!("excludeRedundantToolResults" in policyCall.arguments),
        "no setting is invented when the operator chose none");
});

// ---------------------------------------------------------------------------
// Requirement 4: controls reflect authoritative engine settings and remain
// synchronized across reloads and session changes.
// ---------------------------------------------------------------------------

test("the controls reflect the engine's authoritative candidate settings", () =>
{
    const contextValue = {
        active: projection(),
        candidate: projection({ kind: "candidate", revision: 4, consumedEstimatedTokens: 400 }),
        candidateStale: false,
        promotionCount: 0,
        rebuildCount: 0,
        lastConstructionFailure: "",
        selectionPolicy: selectionPolicy()
    };
    const { dom } = harness(contextValue);
    const found = controls(dom);

    assert.equal(found.select.value, "retain-oldest",
        "the dropdown reflects the engine-reported candidate retention mode");

    const expectations = [
        ["Range-aware superseded source reads", true],
        ["Duplicate tool results", false],
        ["Repeated directory listings", true],
        ["Obsolete diagnostics", false],
        ["Settled historical reasoning", true],
        ["Historical source snapshots", false],
        ["Overlapping-range consolidation", true]
    ];

    for (const [labelText, expected] of expectations)
        assert.equal(checkboxFor(found, labelText).checked, expected,
            "the " + labelText + " control reflects the engine's authoritative setting");
});

test("browser-local experimental selections do not follow a session change", async () =>
{
    const contextValue =
{
        active: projection(),
        candidate: projection({ kind: "candidate", revision: 4, consumedEstimatedTokens: 400 }),
        candidateStale: false,
        promotionCount: 0,
        rebuildCount: 0,
        lastConstructionFailure: "",
        selectionPolicy: selectionPolicy()
    };
    const { dom, app, invocations, widget } = harness(contextValue);
    const found = controls(dom);

    // The operator toggles a checkbox: a browser-local experimental selection.
    const duplicate = checkboxFor(found, "Duplicate tool results");
    duplicate.checked = true;
    duplicate.dispatch("change");
    await flush();

    const firstPolicy = invocations.find((entry) => entry.operation === "session.context.policy");
    assert.ok(firstPolicy !== undefined, "the checkbox change invokes the engine policy operation");
    assert.equal(firstPolicy.arguments.sessionId, "session-a");

    // The session changes: the local selections are not authoritative for the
    // new session, and the controls re-synchronize from its engine report.
    app.state.selectedSession = "session-b";
    await widget.load();

    assert.equal(checkboxFor(found, "Duplicate tool results").checked, false,
        "the control reflects the new session's authoritative engine setting");

    // A later change is the operator's fresh choice for the new session and
    // carries no stale browser-local selection.
    found.select.dispatch("change");
    await flush();

    const policyCalls = invocations.filter((entry) => entry.operation === "session.context.policy");
    const lastPolicy = policyCalls[policyCalls.length - 1];
    assert.ok(lastPolicy !== undefined, "the dropdown change invokes the engine policy operation");
    assert.equal(lastPolicy.arguments.sessionId, "session-b");
    assert.ok(!("excludeRedundantToolResults" in lastPolicy.arguments),
        "a browser-local experimental selection never reaches another session");
});

// ---------------------------------------------------------------------------
// Requirement 5: requested, evaluating and refused states are truthful; an
// invocation error is never cleared prematurely.
// ---------------------------------------------------------------------------

test("an invocation error survives the subsequent context reload", async () =>
{
    const contextValue = {
        active: projection(),
        candidate: projection({ kind: "candidate", revision: 4, consumedEstimatedTokens: 400 }),
        candidateStale: false,
        promotionCount: 0,
        rebuildCount: 0,
        lastConstructionFailure: "",
        selectionPolicy: selectionPolicy()
    };
    const { dom } = harness(contextValue, async (operation) =>
    {
        if (operation === "session.context.policy")
            throw new Error("policy invocation refused by the engine");
        return undefined;
    });
    const found = controls(dom);

    found.select.value = "retain-oldest";
    found.select.dispatch("change");
    await flush();

    // The reload after the failure succeeded, but the invocation error stands.
    const error = found.body.querySelector(".error-text");
    assert.ok(error !== null, "the invocation error is presented");
    assert.ok(error.textContent.includes("policy invocation refused by the engine"),
        "the reload does not clear the invocation error prematurely");
});

test("a retained recalculation during an in-progress construction is presented truthfully", async () =>
{
    const contextValue = {
        active: projection(),
        candidate: projection({ kind: "candidate", revision: 4, consumedEstimatedTokens: 400 }),
        candidateStale: false,
        promotionCount: 0,
        rebuildCount: 0,
        lastConstructionFailure: "",
        selectionPolicy: selectionPolicy()
    };
    const { dom } = harness(contextValue, async (operation) =>
    {
        if (operation === "session.context.policy")
            return {
                content: {
                    recalculationRequested: true,
                    recalculationAccepted: false,
                    recalculationRetained: true,
                    recalculationRefusal: "a candidate construction for this session is already "
                        + "in progress; the requested policy is retained and will be evaluated "
                        + "when that construction settles"
                }
            };
        return undefined;
    });
    const found = controls(dom);

    found.select.value = "retain-oldest";
    found.select.dispatch("change");
    await flush();

    assert.ok(found.body.textContent.includes("retained and will be evaluated"),
        "the retained policy request is presented, never silently discarded");
});

test("the evaluating state is stated as the engine reports it after the reload", async () =>
{
    const contextValue =
{
        active: projection(),
        candidate: projection({ kind: "candidate", revision: 4, consumedEstimatedTokens: 400 }),
        candidateStale: false,
        promotionCount: 0,
        rebuildCount: 0,
        lastConstructionFailure: "",
        selectionPolicy: selectionPolicy(),
        candidateEvaluation: {
            enabled: true, thresholdPercent: 60, state: "evaluating",
            utilizationPercent: 72, activeRevision: 3, evaluationCount: 1,
            candidateMirrorsActive: false, potentialReductionTokens: 0,
            promotionAutomatic: false
        }
    };
    const { dom } = harness(contextValue);
    const found = controls(dom);

    const duplicate = checkboxFor(found, "Duplicate tool results");
    duplicate.checked = true;
    duplicate.dispatch("change");
    await flush();

    assert.ok(found.body.textContent.includes("evaluation in progress"),
        "the engine-reported evaluating state is presented");
});

// ---------------------------------------------------------------------------
// Requirement 8: negative savings are a projected context increase, never a
// concealed zero reduction.
// ---------------------------------------------------------------------------

test("a negative engine-reported reduction is presented as a projected increase", () =>
{
    const contextValue = {
        active: projection(),
        candidate: projection({ kind: "candidate", revision: 4, consumedEstimatedTokens: 650 }),
        candidateStale: false,
        promotionCount: 0,
        rebuildCount: 0,
        lastConstructionFailure: "",
        selectionPolicy: selectionPolicy(),
        candidateEvaluation: {
            enabled: true, thresholdPercent: 60, state: "evaluated",
            utilizationPercent: 72, activeRevision: 3, evaluationCount: 1,
            candidateMirrorsActive: false, potentialReductionTokens: -150,
            promotionAutomatic: false
        }
    };
    const { dom } = harness(contextValue);
    const text = dom.byId("context-body").textContent;

    assert.ok(text.includes("Projected context increase: 150 tokens"),
        "the engine-reported negative reduction is presented as a projected increase");
    assert.ok(!text.includes("Potential reduction: 0 tokens"),
        "the increase is never concealed as zero reduction");
    assert.ok(text.includes("projected context increase: 150 estimated tokens"),
        "the workbench freshness line states the increase as the engine reported it");
});

test("a larger candidate without an evaluation is presented as a projected increase", () =>
{
    const contextValue = {
        active: projection({ consumedEstimatedTokens: 400 }),
        candidate: projection({ kind: "candidate", revision: 4, consumedEstimatedTokens: 500 }),
        candidateStale: false,
        promotionCount: 0,
        rebuildCount: 0,
        lastConstructionFailure: ""
    };
    const { dom } = harness(contextValue);
    const text = dom.byId("context-body").textContent;

    assert.ok(text.includes("Projected context increase: 100 tokens"),
        "the difference of the two reported projections states an increase");
    assert.ok(!text.includes("Potential reduction: 0 tokens"),
        "the increase is never concealed as zero reduction");
});

test("the Promote candidate button promotes the candidate; rendering does not disturb it", async () =>
{
    const contextValue =
{
        active: projection(),
        candidate: projection({ kind: "candidate", revision: 4, consumedEstimatedTokens: 400 }),
        candidateStale: false,
        promotionCount: 0,
        rebuildCount: 0,
        lastConstructionFailure: ""
    };
    const { dom, app, invocations, widget } = harness(contextValue);
    const found = controls(dom);

    assert.equal(found.promoteButton.disabled, false,
        "a fresh, established candidate leaves the promote control enabled");

    // Periodic widget rendering before the promotion: the charts update in
    // place and the promote control is unaffected.
    for (let pass = 0; pass < 5; pass++)
        widget.refresh();

    found.promoteButton.dispatch("click");
    await flush();

    const promoteCall = invocations.find((entry) => entry.operation === "session.promote");
    assert.ok(promoteCall !== undefined, "the Promote candidate button invokes the engine promotion operation");
    assert.equal(promoteCall.arguments.sessionId, "session-a");

    // The candidate revision is promoted: the active projection is the
    // constructed candidate.
    assert.equal(app.state.context.active.revision, 4,
        "the candidate revision becomes the active projection");
    assert.equal(app.state.context.promotionCount, 1);
    assert.ok(found.body.textContent.includes("promotions: 1"),
        "the promotion is presented as the engine reports it");
    assert.equal(found.promoteButton.disabled, true,
        "with no remaining candidate the promote control is unavailable");
});

test("an unsafe-boundary promotion refusal is presented clearly and not cleared", async () =>
{
    const contextValue =
{
        active: projection(),
        candidate: projection({ kind: "candidate", revision: 4, consumedEstimatedTokens: 400 }),
        candidateStale: false,
        promotionCount: 0,
        rebuildCount: 0,
        lastConstructionFailure: ""
    };
    const { dom } = harness(contextValue, async (operation) =>
    {
        if (operation === "session.promote")
            throw new Error("an inference request for this session is in flight; promotion "
                + "occurs only at a safe inference request boundary");
        return undefined;
    });
    const found = controls(dom);

    found.promoteButton.dispatch("click");
    await flush();

    assert.ok(found.body.textContent.includes("Rejected"),
        "the refused promotion is presented truthfully");
    const error = found.body.querySelector(".error-text");
    assert.ok(error !== null && error.textContent.includes("safe inference request boundary"),
        "the unsafe-boundary refusal is presented with its real reason");
});

test("an unavailable candidate leaves the promote control disabled and never promotes", async () =>
{
    const { dom, invocations } = harness({
        active: projection(), candidate: null, candidateStale: false,
        promotionCount: 0, rebuildCount: 0, lastConstructionFailure: ""
    });
    const found = controls(dom);

    assert.equal(found.promoteButton.disabled, true,
        "an unavailable candidate leaves the promote control disabled");

    found.promoteButton.dispatch("click");
    await flush();

    assert.ok(!invocations.some((entry) => entry.operation === "session.promote"),
        "a disabled promote control never invokes promotion");
});