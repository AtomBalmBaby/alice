//
// context_calibration_widget_test.mjs — focused coverage for the
// provider-calibrated context presentation (Mission 11 delivery-liveness
// follow-up).
//
// The widget renders the authoritative presentation data the engine returns:
// the calibrated displayed total and the proportionally normalized category
// breakdown, measured totals distinguished from calibrated estimates,
// identical mirroring totals, engine-reported reduction estimates, absence
// without a measurement, and automatic updates driven by the engine's
// context state without operator intervention. The browser performs no
// independent accounting.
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
        consumedEstimatedTokens: 1000,
        tokenEstimated: true,
        remainingHeadroom: 900,
        capacityTokens: 2000,
        generationReserveTokens: 100,
        estimateMarginTokens: 50,
        itemCount: 12,
        excludedCount: 0,
        excludedCategories: [],
        ...overrides
    };
}

// The engine's calibrated accounting for one measured revision: estimated
// occupancy 1000, provider measurement 1134 (scale 1.134), capacity 2000.
// The calibrated categories 680 + 454 sum exactly to 1134.
function calibratedAccounting()
{
    return {
        capacityEstablished: true,
        capacityTokens: 2000,
        occupiedTokens: 1000,
        contextTokens: 1000,
        toolDefinitionTokens: 0,
        commonInstructionTokens: 0,
        toolDefinitionsReported: false,
        commonInstructionsReported: false,
        generationReserveTokens: 100,
        estimateMarginTokens: 50,
        remainingCapacityTokens: 1766,
        effectiveAdmissionTokens: 1898,
        countingIsEstimate: true,
        basis: "measured",
        projectedTokens: 1134,
        measurementAvailable: true,
        measurementApplies: true,
        measurement: {
            requestId: "infer-1", contextRevision: 3, promptTokens: 1134,
            cachedTokens: null, estimatedPromptTokens: 1000, estimatedDeltaTokens: 0,
            provider: "strata", model: "qwen"
        },
        measurementProvider: "strata",
        measurementModel: "qwen",
        calibrationEstablished: true,
        calibrationScale: 1.134,
        calibrationProvider: "strata",
        calibrationModel: "qwen",
        calibratedDeltaTokens: 0,
        categoryBreakdown: [
            { category: "user_messages", tokens: 600, records: 9, percentage: 60 },
            { category: "tool_results", tokens: 400, records: 3, percentage: 40 }
        ],
        calibratedCategoryBreakdown: [
            { category: "user_messages", tokens: 680, records: 9, percentage: 59.96 },
            { category: "tool_results", tokens: 454, records: 3, percentage: 40.03 }
        ]
    };
}

function calibratedContext()
{
    return {
        active: { ...projection(), accounting: calibratedAccounting() },
        candidate: null,
        candidateStale: false,
        promotionCount: 0,
        rebuildCount: 1,
        candidateEvaluation: {
            enabled: true, thresholdPercent: 60, state: "below-threshold",
            reason: "utilization is below the evaluation threshold; the candidate mirrors the active context",
            utilizationPercent: 56.7, activeRevision: 3, evaluationCount: 0,
            candidateMirrorsActive: true, potentialReductionTokens: 0,
            promotionAutomatic: false
        },
        lastConstructionFailure: ""
    };
}

function uncalibratedContext()
{
    const accounting = calibratedAccounting();

    return {
        active: { ...projection(), accounting: {
            ...accounting,
            basis: "estimated", projectedTokens: 1000,
            measurementAvailable: false, measurementApplies: false,
            measurement: undefined,
            calibrationEstablished: false, calibrationScale: 0,
            calibrationProvider: "", calibrationModel: "",
            calibratedDeltaTokens: 0, calibratedCategoryBreakdown: []
        } },
        candidate: null,
        candidateStale: false,
        promotionCount: 0,
        rebuildCount: 1,
        candidateEvaluation: {
            enabled: true, thresholdPercent: 60, state: "awaiting-context",
            reason: "", utilizationPercent: 0, activeRevision: 0, evaluationCount: 0,
            candidateMirrorsActive: true, potentialReductionTokens: 0,
            promotionAutomatic: false
        },
        lastConstructionFailure: ""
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

function donuts(dom)
{
    return dom.byId("context-body").querySelectorAll(".context-donut");
}

test("the calibrated displayed total and distribution replace the uncalibrated estimates", () =>
{
    const { dom } = harness(calibratedContext());
    const body = dom.byId("context-body");
    const activeSvg = donuts(dom)[0].querySelector("svg");

    // The centre states the provider-calibrated occupancy over the capacity.
    assert.ok(activeSvg.textContent.includes("1,134"));
    assert.ok(activeSvg.textContent.includes("/ 2,000"));
    assert.ok(activeSvg.textContent.includes("56.7%"));

    // The legend presents the engine's calibrated breakdown, whose categories
    // sum exactly to the displayed total.
    assert.ok(body.textContent.includes("user_messages: 680 tokens / 9 records / 60.0%"));
    assert.ok(body.textContent.includes("tool_results: 454 tokens / 3 records / 40.0%"));
    assert.ok(body.textContent.includes("occupied 1,134 (provider-calibrated)"));

    // The raw estimates remain reported for diagnostics, not presented as the
    // displayed totals.
    assert.ok(body.textContent.includes("last measured prompt 1,134 (revision 3, estimated 1,000)"));
});

test("calibrated estimates are distinguished from provider measurements", () =>
{
    const { dom } = harness(calibratedContext());
    const body = dom.byId("context-body");

    assert.ok(body.textContent.includes("provider-calibrated display: scale 1.1340"));
    assert.ok(body.textContent.includes("(strata / qwen)"));
    assert.ok(body.textContent.includes("calibrated category counts are distribution estimates,"));
    assert.ok(body.textContent.includes("never measured token counts"));

    // The arc labels state the calibrated counts are estimates, never
    // individually measured token counts.
    const activeSvg = donuts(dom)[0].querySelector("svg");
    const title = [...activeSvg.querySelectorAll("circle")]
        .find((circle) => circle.querySelector("title")?.textContent?.startsWith("user_messages:"));
    assert.ok(title !== undefined);
    assert.ok(title.querySelector("title").textContent.includes("calibrated estimate"));
});

test("a mirrored candidate displays identical totals and distributions", () =>
{
    const { dom } = harness(calibratedContext());
    const charts = donuts(dom);

    assert.equal(charts.length, 2);
    assert.ok(charts[1].textContent.includes("Candidate context (mirrors active)"));

    const activeSvg = charts[0].querySelector("svg");
    const candidateSvg = charts[1].querySelector("svg");

    assert.equal(activeSvg.textContent, candidateSvg.textContent,
        "the mirrored charts display identical totals and distributions");
    assert.ok(candidateSvg.textContent.includes("1,134"));
    assert.ok(body_has_zero_reduction(dom));
});

function body_has_zero_reduction(dom)
{
    return dom.byId("context-body").textContent.includes("Potential reduction: 0 tokens / 0.0%");
}

test("the engine-reported reduction is presented, never computed in the browser", () =>
{
    const context = calibratedContext();
    context.candidateEvaluation.state = "evaluated";
    context.candidateEvaluation.candidateMirrorsActive = false;
    context.candidateEvaluation.potentialReductionTokens = 180;
    context.candidate = projection({ kind: "candidate", revision: 4, consumedEstimatedTokens: 841 });

    const { dom } = harness(context);
    const text = dom.byId("context-body").textContent;

    assert.ok(text.includes("Potential reduction: 180 tokens"));
    assert.ok(text.includes("Candidate context"));
});

test("without a provider measurement the raw estimate is displayed and no calibration is claimed", () =>
{
    const { dom } = harness(uncalibratedContext());
    const body = dom.byId("context-body");
    const activeSvg = donuts(dom)[0].querySelector("svg");

    assert.ok(activeSvg.textContent.includes("1,000"));
    assert.ok(activeSvg.textContent.includes("50.0%"));
    assert.ok(body.textContent.includes("accounting basis: estimated"));
    assert.ok(!body.textContent.includes("provider-calibrated display"));
    assert.ok(!body.textContent.includes("1,134"));
    assert.ok(body.textContent.includes("user_messages: 600 tokens"));
});

test("the widget updates automatically from the engine's context state without operator intervention", async () =>
{
    // The engine's authoritative state for session.context starts uncalibrated;
    // the engine then reports the calibrated accounting (as its automatic
    // lifecycle and measurement notifications drive). The widget reloads from
    // the engine and re-renders; no button is pressed and no construction,
    // promotion or optimization is posted.
    const dom = createDom();
    dom.panel("context-body");

    let engineState = uncalibratedContext();
    const messages = [];
    const app = {
        state: { selectedSession: "session-a", context: null },
        requestRender: () => {},
        invoke: async (operation) =>
        {
            messages.push(operation);
            return { content: engineState };
        }
    };

    const { initContext } = loadContext(dom);
    app.widgets = {};
    app.widgets.context = initContext(app);
    app.widgets.context.mount();
    await app.widgets.context.load();
    app.widgets.context.refresh();

    assert.ok(dom.byId("context-body").textContent.includes("1,000"));

    engineState = calibratedContext();
    await app.widgets.context.load();
    app.widgets.context.refresh();

    const text = dom.byId("context-body").textContent;
    assert.ok(text.includes("1,134"));
    assert.ok(text.includes("provider-calibrated display: scale 1.1340"));
    assert.deepEqual(messages, ["session.context", "session.context"],
        "only the read-only context retrieval ran; no operator command was posted");
});

test("during recalculation the displayed candidate is indicated as being updated", () =>
{
    const context = calibratedContext();
    context.candidateEvaluation.state = "evaluating";
    context.candidateEvaluation.candidateMirrorsActive = false;
    context.candidateEvaluation.reason =
        "utilization is at or above the evaluation threshold; a candidate is being constructed";
    context.candidate = projection({ kind: "candidate", revision: 4, consumedEstimatedTokens: 841 });

    const { dom } = harness(context);
    const text = dom.byId("context-body").textContent;

    assert.ok(text.includes("the displayed candidate is being updated"));
    assert.ok(text.includes("Candidate context"));
    assert.ok(!text.includes("mirrors active"),
        "recalculation above the threshold is not an intermediate mirroring state");
});