//
// context_lifecycle_widget_test.mjs — the context presentation reflects the
// engine's automatic session context lifecycle: candidate mirroring below the
// evaluation threshold, the engine-reported reduction, measured versus
// estimated accounting, provider readiness, and manual reconstruction offered
// only as a recovery/diagnostic operation.
//

import test from "node:test";
import assert from "node:assert/strict";
import vm from "node:vm";
import { readFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

import { createDom } from "./dom-shim.mjs";

const widgetDirectory = path.join(fileURLToPath(new URL("..", import.meta.url)), "js", "widgets");

function loadContext(dom)
{
    const context = vm.createContext({
        document: dom.document,
        window: dom.window,
        setInterval: (callback) => callback,
        clearInterval: () => {}
    });
    vm.runInContext(readFileSync(path.join(widgetDirectory, "context.js"), "utf8"), context, { filename: "context.js" });
    vm.runInContext("globalThis.loaded = { initContext };", context);
    return context.loaded;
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

function harness(contextValue)
{
    const dom = createDom();
    dom.panel("context-body");
    const messages = [];
    const app = {
        state: { selectedSession: "session-a", context: contextValue },
        requestRender: () => {},
        invoke: async (operation) =>
        {
            messages.push(operation);
            return { content: app.state.context };
        }
    };
    const { initContext } = loadContext(dom);
    app.widgets = {};
    app.widgets.context = initContext(app);
    app.widgets.context.mount();
    app.widgets.context.refresh();
    return { dom, app, messages };
}

function evaluation(overrides = {})
{
    return {
        enabled: true,
        thresholdPercent: 60,
        state: "below-threshold",
        reason: "utilization is below the evaluation threshold; the candidate mirrors the active context",
        utilizationPercent: 50,
        activeRevision: 3,
        evaluationCount: 0,
        candidateMirrorsActive: true,
        potentialReductionTokens: 0,
        promotionAutomatic: false,
        ...overrides
    };
}

test("below the threshold the candidate mirrors the active context with zero reduction", () =>
{
    // A stale, smaller candidate exists, but below the threshold it is not
    // presented: the candidate view mirrors the active context.
    const { dom } = harness({
        active: projection(),
        candidate: projection({ kind: "candidate", revision: 4, consumedEstimatedTokens: 100 }),
        candidateStale: false,
        candidateEvaluation: evaluation()
    });
    const text = dom.byId("context-body").textContent;

    assert.ok(text.includes("Candidate context (mirrors active)"));
    assert.ok(text.includes("Potential reduction: 0 tokens / 0.0%"));
    assert.ok(text.includes("candidate evaluation below-threshold (threshold 60%, utilization 50.0%)"));
    // The mirrored view is not promotable: the Promote candidate control is
    // disabled for it, and promotion never happens implicitly.
    const promote = dom.byId("context-body").querySelector(".context-promote");
    assert.ok(promote !== null, "the promote control is rendered");
    assert.equal(promote.disabled, true, "the mirrored candidate is never promotable");
});

test("an evaluated candidate reports the engine's reduction, never a browser computation", () =>
{
    const { dom } = harness({
        active: projection(),
        candidate: projection({ kind: "candidate", revision: 4, consumedEstimatedTokens: 100 }),
        candidateStale: false,
        candidateEvaluation: evaluation({
            state: "evaluated", utilizationPercent: 72, evaluationCount: 1,
            candidateMirrorsActive: false, potentialReductionTokens: 150,
            reason: "candidate revision 4 evaluated; promotion is not automatic" })
    });
    const text = dom.byId("context-body").textContent;

    assert.ok(text.includes("Candidate context"));
    assert.ok(!text.includes("mirrors active"));
    assert.ok(text.includes("Potential reduction: 150 tokens / 30.0%"));
    assert.ok(text.includes("promotion is not automatic"));
});

test("measured and estimated accounting are distinguished", () =>
{
    const { dom } = harness({
        active: {
            ...projection(),
            accounting: {
                capacityEstablished: true, capacityTokens: 1000, occupiedTokens: 500,
                categoryBreakdown: [], countingIsEstimate: true,
                basis: "measured+estimated", projectedTokens: 460, estimatedDeltaTokens: 60,
                measurementAvailable: true, measurementApplies: true,
                measurement: { requestId: "r1", contextRevision: 3, promptTokens: 400,
                               cachedTokens: 380, estimatedPromptTokens: 520, estimatedDeltaTokens: 60 }
            }
        },
        candidate: null,
        candidateEvaluation: evaluation()
    });
    const text = dom.byId("context-body").textContent;

    assert.ok(text.includes("accounting basis: measured+estimated"));
    assert.ok(text.includes("last measured prompt 400 (revision 3, estimated 520)"));
    assert.ok(text.includes("cached 380"));
    assert.ok(text.includes("growth since the measurement is estimated (60 tokens)"));
});

test("a measurement that does not apply to the projection is stated", () =>
{
    const { dom } = harness({
        active: {
            ...projection(),
            accounting: {
                capacityEstablished: true, capacityTokens: 1000, occupiedTokens: 500,
                categoryBreakdown: [], countingIsEstimate: true,
                basis: "estimated", projectedTokens: 500,
                measurementAvailable: true, measurementApplies: false,
                measurement: { requestId: "r1", contextRevision: 2, promptTokens: 400,
                               cachedTokens: null, estimatedPromptTokens: 520, estimatedDeltaTokens: 0 }
            }
        },
        candidate: null,
        candidateEvaluation: evaluation()
    });
    const text = dom.byId("context-body").textContent;

    assert.ok(text.includes("accounting basis: estimated"));
    assert.ok(text.includes("measurement does not apply to this projection"));
});

test("provider readiness and the automatic context lifecycle are reported", () =>
{
    const { dom } = harness({
        active: null,
        candidate: null,
        candidateEvaluation: evaluation({ state: "awaiting-context" }),
        contextLifecycle: { phase: "awaiting-capacity",
                            reason: "model discovery for provider strata has not settled" },
        providerReadiness: { provider: "strata", model: "qwen", ready: false,
                             discovery: "failed", message: "connection refused" }
    });
    const text = dom.byId("context-body").textContent;

    assert.ok(text.includes("provider strata / qwen: failed — connection refused"));
    assert.ok(text.includes("context awaiting-capacity — model discovery for provider strata has not settled"));
});

test("manual reconstruction is offered only as a recovery and diagnostic operation", async () =>
{
    const { dom, messages } = harness({
        active: projection(), candidate: null, candidateEvaluation: evaluation()
    });
    const body = dom.byId("context-body");
    const text = body.textContent;

    assert.ok(text.includes("Recovery and diagnostics"));
    assert.ok(text.includes("Reconstruct context (recovery)"));
    assert.ok(text.includes("Evaluate candidate now (diagnostic)"));
    assert.ok(!text.includes("Evaluate optimization"));
    // Rendering never initiates construction.
    assert.deepEqual(messages, []);
});
