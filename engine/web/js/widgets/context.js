// context.js — native engine context projection dashboard.
//
// This widget only presents settled session.context state and posts existing
// session.rebuild, session.promote and session.optimize operations.
//
// The visualization is two equal-sized circular donut charts — the active context
// and the candidate context — drawn from the engine's own accounting. Each category
// keeps one consistent colour across both charts and the legend, unused capacity is
// dark grey, and each centre states the occupied tokens over the total capacity and
// the utilization percentage. The candidate centre is the animated press-and-hold
// promotion control; there is no separate promotion button.
//
// Physical context capacity, occupied tokens and the effective admission budget are
// three distinct reported quantities and are never conflated. Where the engine
// established no capacity, absence is stated: no measurement is fabricated and no
// chart proportion is invented.
//
// When the engine establishes a provider calibration, the displayed occupancy
// and the category breakdown are the engine's proportionally normalized
// projection of the provider measurement of the same provider and model.
// Calibrated category counts are estimates of the distribution and are
// labelled as such; they are never presented as individual provider
// measurements, and the browser performs no independent accounting.

function initContext(app)
{
    const body = document.getElementById("context-body");

    let error = "";
    let contentContainer = null;
    let errorContainer = null;
    let promotionStatus = "idle";
    let promotionProgress = 0;
    let promotionTimer = null;
    let promotionRequested = false;
    let promotionBaseline = 0;
    let workbenchContainer = null;

    // One fixed mapping from the engine's accounting category to its presented
    // colour. A category keeps the same colour in both charts and in the legend,
    // and a category this mapping does not name presents the neutral colour.
    const CATEGORY_COLOURS =
    {
        user_messages: "#5b8ff9",
        instructions: "#5b8ff9",
        assistant_responses: "#6fbf8f",
        tool_results: "#6fbf8f",
        tool_invocations: "#d9a441",
        tool_definitions: "#9a7fd0",
        common_instructions: "#9a7fd0",
        todos: "#f2c94c",
        handoff: "#ffb86c"
    };

    const NEUTRAL_CATEGORY_COLOUR = "#8a93a0";

    // Unused capacity is dark grey.
    const UNUSED_CAPACITY_COLOUR = "#303030";

    const RING_RADIUS = 68;
    const RING_WIDTH = 56;

    function formatTokens(value)
    {
        return Number(value).toLocaleString("en-US");
    }

    function finiteNumber(value)
    {
        return typeof value === "number" && Number.isFinite(value) ? value : null;
    }

    function categoryColour(category)
    {
        const colour = CATEGORY_COLOURS[category];

        return typeof colour === "string" ? colour : NEUTRAL_CATEGORY_COLOUR;
    }

    function capacityFor(summaryValue)
    {
        if (summaryValue === null || summaryValue === undefined)
            return null;

        const accounting = summaryValue.accounting ?? null;
        // The engine's accounting is the source. When the engine established a
        // provider calibration, the displayed occupancy is its calibrated
        // projection; otherwise the reported estimates are displayed. The
        // browser presents reported values; it never computes composition.
        const calibrated = accounting !== null && accounting.calibrationEstablished === true;
        const consumed = calibrated && finiteNumber(accounting.projectedTokens) !== null
            ? finiteNumber(accounting.projectedTokens)
            : (finiteNumber(accounting?.occupiedTokens)
               ?? finiteNumber(summaryValue.consumedEstimatedTokens));
        const capacity = finiteNumber(accounting?.capacityTokens)
            ?? finiteNumber(summaryValue.capacityTokens);

        // Without an established physical capacity there is nothing to draw a
        // proportion against: absence is reported, never substituted by consumed
        // tokens plus headroom or by any invented capacity.
        if (consumed === null || capacity === null || capacity <= 0)
            return null;

        const reserve = Math.max(0, finiteNumber(accounting?.generationReserveTokens)
                ?? finiteNumber(summaryValue.generationReserveTokens) ?? 0)
            + Math.max(0, finiteNumber(accounting?.estimateMarginTokens)
                ?? finiteNumber(summaryValue.estimateMarginTokens) ?? 0);
        const reserved = Math.min(Math.max(0, reserve), Math.max(0, capacity - consumed));
        const unused = Math.max(0, capacity - consumed - reserved);

        return {
            consumed: Math.max(0, consumed), capacity, reserved, unused,
            estimated: accounting !== null
                ? accounting.countingIsEstimate === true
                : summaryValue.tokenEstimated === true,
            itemCount: finiteNumber(summaryValue.itemCount) ?? 0,
            remainingCapacity: finiteNumber(accounting?.remainingCapacityTokens) ?? 0,
            // The effective admission budget, reported by the engine as its own
            // quantity and distinct from occupied tokens and physical capacity.
            admissionBudget: finiteNumber(accounting?.effectiveAdmissionTokens)
                ?? finiteNumber(summaryValue.effectiveAdmissionTokens),
            categories: calibrated && Array.isArray(accounting.calibratedCategoryBreakdown)
                ? accounting.calibratedCategoryBreakdown
                : (Array.isArray(accounting?.categoryBreakdown) ? accounting.categoryBreakdown : []),
            calibrated
        };
    }

    function svgElement(name, attributes)
    {
        const element = typeof document.createElementNS === "function"
            ? document.createElementNS("http://www.w3.org/2000/svg", name)
            : document.createElement(name);
        for (const key in attributes)
            element.setAttribute(key, attributes[key]);
        return element;
    }

    function addSvgElement(svg, name, attributes)
    {
        const element = svgElement(name, attributes);
        svg.appendChild(element);
        return element;
    }

    function svgTitle(parent, text)
    {
        const title = svgElement("title", {});
        title.textContent = text;
        parent.appendChild(title);
        return title;
    }

    function describeSegment(category, tokens, capacity, extra)
    {
        const percent = capacity > 0 ? tokens / capacity * 100 : 0;

        return category + ": " + formatTokens(tokens) + " tokens, "
            + percent.toFixed(1) + "% of capacity" + (extra ? "; " + extra : "");
    }

    function setPromotionStatus(status)
    {
        promotionStatus = status;
        app.requestRender("context");
    }

    function resetPromotionHold()
    {
        if (promotionTimer !== null)
        {
            clearInterval(promotionTimer);
            promotionTimer = null;
        }
        promotionProgress = 0;
        promotionRequested = false;
        if (promotionStatus !== "pending")
            setPromotionStatus("idle");
    }

    function beginPromotionHold(candidate, stale)
    {
        if (candidate === null || candidate === undefined || stale || promotionRequested
            || promotionStatus === "pending")
            return;
        promotionRequested = true;
        promotionBaseline = app.state.context?.promotionCount ?? 0;
        promotionProgress = 0;
        setPromotionStatus("holding");
        const started = Date.now();
        promotionTimer = setInterval(() =>
        {
            promotionProgress = Math.min(1, (Date.now() - started) / 2000);
            app.requestRender("context");
            if (promotionProgress >= 1 && promotionTimer !== null)
            {
                clearInterval(promotionTimer);
                promotionTimer = null;
                setPromotionStatus("pending");
                promoteCandidate();
            }
        }, 16);
    }

    async function promoteCandidate()
    {
        if (!promotionRequested)
            return;
        try
        {
            await app.invoke("session.promote", { sessionId: app.state.selectedSession });
            await load();
            const promoted = (app.state.context?.promotionCount ?? 0) > promotionBaseline;
            setPromotionStatus(promoted ? "confirmed" : "pending");
            promotionRequested = false;
        }
        catch (invocationError)
        {
            error = invocationError.message;
            promotionRequested = false;
            setPromotionStatus("rejected");
            app.requestRender("context");
        }
    }

    async function load()
    {
        if (app.state.selectedSession === "")
            return;
        try
        {
            const result = await app.invoke("session.context", { sessionId: app.state.selectedSession });
            app.state.context = result.content;
            error = "";
        }
        catch (invocationError)
        {
            error = invocationError.message;
        }
        app.requestRender("context");
    }

    async function command(operation)
    {
        if (app.state.selectedSession === "")
        {
            error = "select a session first";
            app.requestRender("context");
            return;
        }
        try
        {
            await app.invoke(operation, { sessionId: app.state.selectedSession });
            error = "";
        }
        catch (invocationError)
        {
            error = invocationError.message;
        }
        await load();
    }

    // The mutually exclusive source retention modes, in the order the engine
    // documents them. Only one applies at a time.
    const RETENTION_MODES = [
        "consolidate-overlapping",
        "replace-superseded",
        "retain-oldest",
        "retain-historical"
    ];

    // The independently composable exclusion strategies.
    const COMPOSABLE_STRATEGIES = [
        { key: "excludeSupersededFileReads", label: "Range-aware superseded source reads" },
        { key: "excludeRedundantToolResults", label: "Duplicate tool results" },
        { key: "excludeRepeatedDirectoryListings", label: "Repeated directory listings" },
        { key: "excludeObsoleteDiagnostics", label: "Obsolete diagnostics" },
        { key: "excludeSettledHistoricalReasoning", label: "Settled historical reasoning" },
        { key: "excludeHistoricalSourceSnapshots", label: "Historical source snapshots" },
        { key: "excludeConsolidatedSourceRanges", label: "Overlapping-range consolidation" }
    ];

    // The experimental candidate controls the operator has chosen. They apply to an
    // independently constructed candidate only: they never alter the active
    // projection and never implicitly promote. Null means the engine's configured
    // policy stands and no experimental choice has been made — absence is stated,
    // never invented as a setting.
    let candidateRetentionMode = null;
    let candidateStrategies = null;
    let retentionSelect = null;
    let strategyChecks = [];
    let workbenchStatusContainer = null;
    let workbenchStatus = "";

    async function applyCandidatePolicy(recalculate)
    {
        if (app.state.selectedSession === "")
        {
            error = "select a session first";
            app.requestRender("context");
            return;
        }

        const arguments = { sessionId: app.state.selectedSession, recalculate };

        if (candidateRetentionMode !== null)
            arguments.sourceRetentionMode = candidateRetentionMode;

        if (candidateStrategies !== null)
            for (const strategy of COMPOSABLE_STRATEGIES)
                arguments[strategy.key] = candidateStrategies[strategy.key];

        try
        {
            const result = await app.invoke("session.context.policy", arguments);
            error = "";
            workbenchStatus = result.content?.recalculationAccepted === true
                ? "candidate recalculation requested under the experimental policy; the active "
                  + "projection is untouched and no promotion was performed"
                : (result.content?.recalculationRefusal ??
                   "the experimental policy was set; recalculation was not requested");
        }
        catch (invocationError)
        {
            error = invocationError.message;
            workbenchStatus = "";
        }

        await load();
    }

    function mountWorkbench()
    {
        const panel = document.createElement("details");
        panel.className = "context-workbench";
        const summary = document.createElement("summary");
        summary.textContent = "Context optimization workbench (experimental candidate)";
        panel.appendChild(summary);

        const note = document.createElement("div");
        note.className = "hint";
        note.textContent = "Experimental settings apply to an independently constructed candidate only. They never alter the active projection and never implicitly promote it. Promotion remains the separate safe-boundary control. All accounting and policy evaluation stay engine-owned; this surface is a control and presentation surface only. No forced summarization is performed.";
        panel.appendChild(note);

        const modeRow = document.createElement("div");
        modeRow.className = "row";
        const modeLabel = document.createElement("label");
        modeLabel.textContent = "Source retention mode (mutually exclusive): ";
        retentionSelect = document.createElement("select");

        for (const mode of RETENTION_MODES)
        {
            const option = document.createElement("option");
            option.value = mode;
            option.textContent = mode;
            retentionSelect.appendChild(option);
        }

        retentionSelect.addEventListener("change", () =>
        {
            candidateRetentionMode = retentionSelect.value;
            applyCandidatePolicy(false);
        });

        modeLabel.appendChild(retentionSelect);
        modeRow.appendChild(modeLabel);
        panel.appendChild(modeRow);

        strategyChecks = [];

        for (const strategy of COMPOSABLE_STRATEGIES)
        {
            const row = document.createElement("div");
            row.className = "row";
            const check = document.createElement("input");
            check.type = "checkbox";
            check.addEventListener("change", () =>
            {
                candidateStrategies = candidateStrategies ?? {};
                candidateStrategies[strategy.key] = check.checked;
                applyCandidatePolicy(false);
            });
            const label = document.createElement("label");
            label.textContent = strategy.label;
            label.appendChild(check);
            row.appendChild(label);
            panel.appendChild(row);
            strategyChecks.push({ key: strategy.key, check });
        }

        const recalculateButton = document.createElement("button");
        recalculateButton.textContent = "Recalculate candidate under these settings";
        recalculateButton.addEventListener("click", () => applyCandidatePolicy(true));
        panel.appendChild(recalculateButton);

        workbenchStatusContainer = document.createElement("div");
        workbenchStatusContainer.className = "hint";
        panel.appendChild(workbenchStatusContainer);

        workbenchContainer = document.createElement("div");
        panel.appendChild(workbenchContainer);

        body.appendChild(panel);
    }
    function mount()
    {
        contentContainer = document.createElement("div");
        body.appendChild(contentContainer);

        // The engine establishes, reconciles and evaluates the context
        // automatically. Manual reconstruction and evaluation remain only as
        // explicit recovery and diagnostic operations.
        const recovery = document.createElement("details");
        recovery.className = "context-recovery";
        const summary = document.createElement("summary");
        summary.textContent = "Recovery and diagnostics";
        recovery.appendChild(summary);
        const controls = document.createElement("div");
        controls.className = "row";
        for (const item of
            [{ text: "Reconstruct context (recovery)", operation: "session.rebuild" },
             { text: "Evaluate candidate now (diagnostic)", operation: "session.optimize" }])
        {
            const button = document.createElement("button");
            button.textContent = item.text;
            button.addEventListener("click", () => command(item.operation));
            controls.appendChild(button);
        }
        recovery.appendChild(controls);
        body.appendChild(recovery);
        mountWorkbench();
        errorContainer = document.createElement("div");
        body.appendChild(errorContainer);
    }

    function addCenterText(svg, y, text, className)
    {
        const textElement = addSvgElement(svg, "text",
            { x: "110", y: String(y), "text-anchor": "middle", class: className });
        textElement.textContent = text;
        return textElement;
    }

    // One circular donut for one projection. The physical ring is drawn as unused
    // capacity in dark grey; every accounted category is drawn as its own coloured
    // arc proportional to the established physical capacity, so the arcs never
    // exceed the ring. The centre states occupied tokens over the total capacity
    // and the utilization percentage.
    function drawDonut(label, summaryValue, candidate, stale)
    {
        const chart = document.createElement("div");
        chart.className = "context-donut";
        chart.dataset.chart = candidate ? "candidate" : "active";
        const heading = document.createElement("div");
        heading.className = "context-donut-title";
        heading.textContent = label;
        chart.appendChild(heading);

        // The chart is an SVG element in the SVG namespace: an ordinary HTML
        // element named svg has no intrinsic size and paints nothing, which is
        // how the charts were absent while the accounting was present.
        const svg = svgElement("svg",
            { viewBox: "0 0 220 220", role: "img",
              "aria-label": label + " context chart" });
        chart.appendChild(svg);

        const data = capacityFor(summaryValue);
        const circumference = 2 * Math.PI * RING_RADIUS;

        // The ring itself: unused capacity in dark grey. It is always drawn, so the
        // two charts are always visibly present as equal-sized circles.
        addSvgElement(svg, "circle",
            { cx: "110", cy: "110", r: String(RING_RADIUS), fill: "none",
              stroke: UNUSED_CAPACITY_COLOUR, "stroke-width": String(RING_WIDTH) });

        if (data !== null)
        {
            let offset = 0;

            for (const category of data.categories)
            {
                const name = typeof category.category === "string" ? category.category : "";
                const tokens = finiteNumber(category.tokens) ?? 0;

                if (tokens <= 0)
                    continue;

                // The arc is proportional to the established physical capacity and
                // never extends past the ring.
                const length = Math.min(circumference * tokens / data.capacity, circumference - offset);

                if (length <= 0)
                    continue;

                const arc = addSvgElement(svg, "circle",
                    { cx: "110", cy: "110", r: String(RING_RADIUS), fill: "none",
                      stroke: categoryColour(name), "stroke-width": String(RING_WIDTH),
                      "stroke-dasharray": length + " " + (circumference - length),
                      "stroke-dashoffset": String(-offset),
                      transform: "rotate(-90 110 110)" });

                svgTitle(arc, describeSegment(name, tokens, data.capacity,
                    data.calibrated ? "calibrated estimate"
                        : (data.estimated ? "estimated" : "measured")));

                offset += length;
            }

            // The remaining accounted capacity that is reserved for generation and
            // estimation margin, drawn dark grey as unused capacity.
            if (data.reserved > 0)
            {
                const reservedLength = Math.min(circumference * data.reserved / data.capacity,
                                               circumference - offset);

                if (reservedLength > 0)
                {
                    const reservedArc = addSvgElement(svg, "circle",
                        { cx: "110", cy: "110", r: String(RING_RADIUS), fill: "none",
                          stroke: UNUSED_CAPACITY_COLOUR, "stroke-width": String(RING_WIDTH),
                          "stroke-dasharray": reservedLength + " " + (circumference - reservedLength),
                          "stroke-dashoffset": String(-offset),
                          transform: "rotate(-90 110 110)" });

                    svgTitle(reservedArc, "Reserved capacity: " + formatTokens(data.reserved)
                        + " tokens of unused capacity");
                }
            }

            const occupiedPercent = data.consumed / data.capacity * 100;

            addCenterText(svg, 91, formatTokens(data.consumed), "context-center-value");
            addCenterText(svg, 108, "/ " + formatTokens(data.capacity), "context-center-total");
            addCenterText(svg, 125, occupiedPercent.toFixed(1) + "%", "context-center-percent");
        }
        else
        {
            // No established physical capacity: the absence is stated. No occupied
            // proportion, no utilization percentage and no capacity are invented.
            addCenterText(svg, 100, "Capacity", "context-center-value");
            addCenterText(svg, 117, "not established", "context-center-total");
        }

        if (candidate)
        {
            const unavailable = summaryValue === null || summaryValue === undefined || stale || data === null;
            let centreLabel = unavailable ? (stale ? "Stale" : "Unavailable") : "Promote";
            if (!unavailable)
            {
                if (promotionStatus === "holding") centreLabel = "Hold";
                if (promotionStatus === "pending") centreLabel = "Pending";
                if (promotionStatus === "rejected") centreLabel = "Rejected";
                if (promotionStatus === "confirmed") centreLabel = "Promoted";
            }

            if (!unavailable)
            {
                addSvgElement(svg, "circle",
                    { cx: "110", cy: "110", r: "49", fill: "none",
                      stroke: "var(--panel-border)", "stroke-width": "3" });
                addSvgElement(svg, "circle",
                    { cx: "110", cy: "110", r: "49", fill: "none", stroke: "#ffb86c",
                      "stroke-width": "4",
                      "stroke-dasharray": (2 * Math.PI * 49 * promotionProgress) + " " + (2 * Math.PI * 49),
                      transform: "rotate(-90 110 110)" });
            }
            addCenterText(svg, 147, centreLabel, "context-center-promote");

            if (!unavailable)
            {
                svg.setAttribute("tabindex", "0");
                svg.setAttribute("role", "button");
                svg.setAttribute("aria-label", "Hold candidate context to promote");
                svg.addEventListener("pointerdown", () => beginPromotionHold(summaryValue, stale));
                svg.addEventListener("pointerup", resetPromotionHold);
                svg.addEventListener("pointerleave", resetPromotionHold);
                svg.addEventListener("keydown", (event) =>
                {
                    if (event.key === " " || event.key === "Enter")
                    {
                        event.preventDefault();
                        beginPromotionHold(summaryValue, stale);
                    }
                });
                svg.addEventListener("keyup", (event) =>
                {
                    if (event.key === " " || event.key === "Enter")
                    {
                        event.preventDefault();
                        resetPromotionHold();
                    }
                });
            }
            else
            {
                svg.setAttribute("aria-disabled", "true");
            }
        }
        contentContainer.appendChild(chart);
    }

    // The legend: every accounted category with its own colour, so the chart's
    // colours are readable and consistent across both charts. Unused capacity is
    // dark grey and its quantity comes from the engine's reported accounting.
    function drawLegend(categories, data)
    {
        const legend = document.createElement("div");
        legend.className = "context-legend";

        const unused = document.createElement("div");
        unused.className = "context-legend-item";
        const swatch = document.createElement("span");
        swatch.className = "context-legend-swatch";
        swatch.style.background = UNUSED_CAPACITY_COLOUR;
        unused.appendChild(swatch);

        unused.appendChild(document.createTextNode(
            data === null ? "unused capacity: capacity not established"
                : "unused capacity: " + formatTokens(data.unused) + " tokens"
                + (data.reserved > 0 ? " (reserved " + formatTokens(data.reserved) + ")" : "")));

        legend.appendChild(unused);

        for (const category of categories)
        {
            const name = typeof category.category === "string" ? category.category : "";
            const item = document.createElement("div");
            item.className = "context-legend-item";

            const colour = document.createElement("span");
            colour.className = "context-legend-swatch";
            colour.style.background = categoryColour(name);
            item.appendChild(colour);

            const tokens = finiteNumber(category.tokens) ?? 0;
            // The share of occupied context is the percentage the engine's own
            // accounting reports; it is presented as reported, never recomputed.
            const reported = finiteNumber(category.percentage);

            item.appendChild(document.createTextNode(
                name + ": " + formatTokens(tokens) + " tokens / "
                + (category.records ?? 0) + " records"
                + (reported === null ? "" : " / " + reported.toFixed(1) + "% of occupied")));

            legend.appendChild(item);
        }

        return legend;
    }

    // The workbench presentation: active and candidate policy identities, per-strategy
    // exclusion statistics and token savings, the truthful candidate freshness and
    // the measured construction cost. Every figure is the engine's report; the
    // browser computes no accounting. Savings are estimates and are reported per
    // strategy, so a combination is never double-counted.
    function renderWorkbench(context)
    {
        if (workbenchContainer === null)
            return;

        workbenchContainer.textContent = "";

        // Candidate freshness is the engine's own report and is stated regardless
        // of whether a selection policy was reported: an unreported policy is
        // absence, and it never conceals the freshness this projection actually has.
        const freshness = document.createElement("div");
        freshness.className = "hint";
        freshness.textContent = "candidate freshness: "
            + (context.candidateStale === true
                ? "stale — it does not incorporate information committed since its construction"
                : "fresh")
            + " | potential reduction "
            + formatTokens(finiteNumber(context.candidateEvaluation?.potentialReductionTokens) ?? 0)
            + " estimated tokens";
        workbenchContainer.appendChild(freshness);

        const policies = context.selectionPolicy ?? null;

        if (policies === null)
        {
            const hint = document.createElement("div");
            hint.className = "hint";
            hint.textContent =
                "Selection policy has not been reported by the engine for this session.";
            workbenchContainer.appendChild(hint);
            return;
        }

        // The controls reflect the engine's reported candidate policy, so the
        // surface never claims a setting the engine does not hold.
        if (retentionSelect !== null && typeof policies.candidateSourceRetentionMode === "string")
            retentionSelect.value = policies.candidateSourceRetentionMode;

        if (strategyChecks !== null && candidateStrategies !== null)
            for (const entry of strategyChecks)
                if (candidateStrategies[entry.key] !== undefined)
                    entry.check.checked = candidateStrategies[entry.key];

        const identities = document.createElement("div");
        identities.className = "hint";
        identities.textContent =
            "active policy: " + (policies.activePolicyIdentity || "(none reported)")
            + " | candidate policy: " + (policies.candidatePolicyIdentity || "(none)")
            + " | configured: " + (policies.configuredPolicyIdentity || "(not reported)")
            + " | experimental candidate policy: "
            + (policies.experimentalCandidatePolicyEstablished === true ? "established" : "not established");
        workbenchContainer.appendChild(identities);

        const modeLine = document.createElement("div");
        modeLine.className = "hint";
        modeLine.textContent = "source retention mode in effect: "
            + (policies.sourceRetentionMode || "(not reported)")
            + " | promotion pressure " + (policies.promotionPressurePercent ?? "not reported")
            + "% | churn bound " + (policies.promotionChurnBound ?? "not reported");
        workbenchContainer.appendChild(modeLine);

        workbenchContainer.appendChild(exclusionTable("Active", policies.activeExclusions));
        workbenchContainer.appendChild(exclusionTable("Candidate", policies.candidateExclusions));

        workbenchContainer.appendChild(costLine("Active", policies.activeConstructionCost));
        workbenchContainer.appendChild(costLine("Candidate", policies.candidateConstructionCost));

        if (workbenchStatus !== "")
        {
            const status = document.createElement("div");
            status.className = "hint";
            status.textContent = workbenchStatus;
            workbenchContainer.appendChild(status);
        }
    }

    // One strategy's exclusion accounting: records excluded and estimated token
    // savings. A strategy the engine did not apply reports no savings; nothing is
    // inferred for it.
    function exclusionTable(label, exclusions)
    {
        const container = document.createElement("div");
        container.className = "hint";

        if (!Array.isArray(exclusions) || exclusions.length === 0)
        {
            container.textContent = label + " exclusions: none reported";
            return container;
        }

        const parts = [];
        let total = 0;

        for (const entry of exclusions)
        {
            const saved = finiteNumber(entry.savedEstimatedTokens) ?? 0;
            total += saved;
            parts.push(entry.strategy + ": " + (entry.excludedRecords ?? 0) + " records, "
                + formatTokens(saved) + " estimated tokens saved");
        }

        container.textContent = label + " exclusions (estimated, per strategy so a"
            + " combination is never double-counted): " + parts.join(" | ")
            + " | total " + formatTokens(total) + " estimated tokens";

        return container;
    }

    // The measured construction cost with its phases separate. A phase that did not
    // occur is reported as unmeasured; absence of a projection is reported as
    // absence, never estimated in its place.
    function costLine(label, cost)
    {
        const container = document.createElement("div");
        container.className = "hint";

        if (cost === null || cost.established !== true)
        {
            container.textContent = label + " construction cost: not measured (no projection)";
            return container;
        }

        const phase = (name, measured, milliseconds) =>
            name + " " + (measured === true ? formatTokens(milliseconds) + " ms" : "unmeasured");

        container.textContent = label + " construction cost: "
            + phase("scheduling", cost.scheduleMeasured, cost.scheduleMs ?? 0)
            + " | " + phase("retrieval", cost.retrievalMeasured, cost.retrievalMs ?? 0)
            + " | " + phase("construction", cost.buildMeasured, cost.buildMs ?? 0)
            + " | " + phase("persistence", cost.persistenceMeasured, cost.persistenceMs ?? 0)
            + " | total " + (cost.totalMeasured === true
                ? formatTokens(cost.totalMs ?? 0) + " ms" : "unmeasured")
            + " (compaction economics charges " + formatTokens(cost.compactionMs ?? 0) + " ms)";

        return container;
    }

    function refresh()
    {
        contentContainer.textContent = "";
        const context = app.state.context;
        if (app.state.selectedSession === "")
        {
            const hint = document.createElement("div");
            hint.className = "hint";
            hint.textContent = "No session is selected.";
            contentContainer.appendChild(hint);
        }
        else if (context === null || context === undefined)
        {
            const hint = document.createElement("div");
            hint.className = "hint";
            hint.textContent = "Context information has not been loaded yet.";
            contentContainer.appendChild(hint);
        }
        else
        {
            const charts = document.createElement("div");
            charts.className = "context-donuts";
            contentContainer.appendChild(charts);
            const oldContainer = contentContainer;
            contentContainer = charts;
            const evaluation = context.candidateEvaluation ?? null;
            const mirrors = evaluation !== null && evaluation.candidateMirrorsActive === true;

            drawDonut("Active context", context.active, false, false);

            // Until the engine evaluates a candidate (below the evaluation
            // threshold, or while one is not yet evaluated), the candidate view
            // mirrors the active context and reports no potential reduction.
            if (mirrors)
            {
                drawDonut("Candidate context (mirrors active)", context.active, false, false);
                const mirrored = charts.lastElementChild;
                if (mirrored !== null)
                    mirrored.dataset.chart = "candidate";
            }
            else
                drawDonut("Candidate context", context.candidate, true, context.candidateStale === true);
            contentContainer = oldContainer;

            const activeCapacity = capacityFor(context.active);
            const candidateCapacity = capacityFor(context.candidate);

            if (evaluation === null && context.active && context.candidate
                && activeCapacity !== null && candidateCapacity !== null)
            {
                // An engine that reports no candidate evaluation: the reduction
                // is the difference of the two reported projections.
                const reduction = document.createElement("div");
                reduction.className = "context-reduction";
                const tokenReduction = Math.max(0, activeCapacity.consumed - candidateCapacity.consumed);
                const percentReduction = activeCapacity.consumed > 0
                    ? tokenReduction / activeCapacity.consumed * 100 : 0;
                reduction.textContent = "Potential reduction: " + formatTokens(tokenReduction)
                    + " tokens / " + percentReduction.toFixed(1) + "%";
                contentContainer.appendChild(reduction);
            }
            else if (context.active && evaluation !== null)
            {
                // The engine reports the potential reduction; the browser does
                // not compute it.
                const reduction = document.createElement("div");
                reduction.className = "context-reduction";
                const tokenReduction = Math.max(0, finiteNumber(evaluation.potentialReductionTokens) ?? 0);
                const percentReduction = activeCapacity !== null && activeCapacity.consumed > 0
                    ? tokenReduction / activeCapacity.consumed * 100 : 0;
                reduction.textContent = "Potential reduction: " + formatTokens(tokenReduction)
                    + " tokens / " + percentReduction.toFixed(1) + "%";
                contentContainer.appendChild(reduction);
            }

            // The engine's automatic lifecycle, stated as the engine holds it.
            const lifecycle = context.contextLifecycle ?? null;
            const readiness = context.providerReadiness ?? null;
            const status = document.createElement("div");
            status.className = "context-lifecycle";
            const parts = [];
            if (readiness !== null)
                parts.push("provider " + (readiness.provider || "(not selected)")
                    + (readiness.model ? " / " + readiness.model : "")
                    + ": " + (readiness.ready === true ? "ready" : (readiness.discovery ?? "unknown"))
                    + (readiness.message ? " — " + readiness.message : ""));
            if (lifecycle !== null)
                parts.push("context " + lifecycle.phase + (lifecycle.reason ? " — " + lifecycle.reason : ""));
            else if (evaluation !== null)
                parts.push("context lifecycle: the session's agent loop is not established");
            if (evaluation !== null)
                parts.push("candidate evaluation " + evaluation.state
                    + (evaluation.enabled === true
                        ? " (threshold " + evaluation.thresholdPercent + "%, utilization "
                          + (finiteNumber(evaluation.utilizationPercent) ?? 0).toFixed(1) + "%)"
                        : "")
                    + (evaluation.reason ? " — " + evaluation.reason : ""));
            if (evaluation !== null && evaluation.state === "evaluating" && !mirrors)
                parts.push("the displayed candidate is being updated; recalculation is in progress"
                    + "; the retained candidate is replaced atomically when a newer valid"
                    + " candidate becomes available, and advancing the active revision does not"
                    + " discard it");
            for (const part of parts)
            {
                const line = document.createElement("div");
                line.className = "hint";
                line.textContent = part;
                status.appendChild(line);
            }
            contentContainer.appendChild(status);

            // The three quantities are stated separately and never conflated:
            // occupied tokens, the effective admission budget, and the provider's
            // physical context capacity.
            const quantities = document.createElement("div");
            quantities.className = "context-quantities";

            const occupied = activeCapacity !== null ? activeCapacity.consumed
                : finiteNumber(context.active?.accounting?.occupiedTokens);
            const capacity = finiteNumber(context.active?.accounting?.capacityTokens)
                ?? finiteNumber(context.active?.capacityTokens);
            const admission = finiteNumber(context.active?.accounting?.effectiveAdmissionTokens)
                ?? finiteNumber(context.active?.effectiveAdmissionTokens);

            quantities.appendChild(document.createTextNode(
                "occupied " + (occupied === null ? "not reported" : formatTokens(occupied))
                + (activeCapacity !== null && activeCapacity.calibrated ? " (provider-calibrated)" : "")
                + " · admission budget "
                + (admission !== null && admission > 0 ? formatTokens(admission) : "not established")
                + " · physical capacity "
                + (capacity !== null && capacity > 0 ? formatTokens(capacity) : "not established")));

            contentContainer.appendChild(quantities);

            // The chart legend is the engine's accounting, not browser math.
            const activeAccounting = context.active?.accounting ?? null;
            const categories = activeAccounting !== null
                && activeAccounting.calibrationEstablished === true
                && Array.isArray(activeAccounting.calibratedCategoryBreakdown)
                ? activeAccounting.calibratedCategoryBreakdown
                : (activeAccounting?.categoryBreakdown ?? []);

            if (Array.isArray(categories) && categories.length > 0)
                contentContainer.appendChild(drawLegend(categories, activeCapacity));
            else
            {
                const breakdown = document.createElement("div");
                breakdown.className = "hint";
                breakdown.textContent =
                    "Category breakdown unavailable: no established active context projection.";
                contentContainer.appendChild(breakdown);
            }

            // Measured versus estimated: the provider-reported prompt tokens of
            // the last completed request are authoritative for its projection;
            // growth since is an estimate and is labelled as one.
            const accounting = context.active?.accounting ?? null;
            const estimate = document.createElement("div");
            estimate.className = "hint";
            if (accounting !== null && accounting.basis !== undefined)
            {
                const measurement = accounting.measurement ?? null;
                let text = "accounting basis: " + accounting.basis
                    + " · projected " + formatTokens(finiteNumber(accounting.projectedTokens) ?? 0) + " tokens";
                if (measurement !== null)
                    text += " · last measured prompt " + formatTokens(measurement.promptTokens)
                        + " (revision " + measurement.contextRevision + ", estimated "
                        + formatTokens(measurement.estimatedPromptTokens) + ")"
                        + (measurement.cachedTokens !== null && measurement.cachedTokens !== undefined
                            ? " · cached " + formatTokens(measurement.cachedTokens) : "")
                        + (accounting.measurementApplies === true ? "" : " · measurement does not apply to this projection");
                if (accounting.basis === "measured+estimated")
                    text += " · growth since the measurement is estimated ("
                        + formatTokens(finiteNumber(accounting.estimatedDeltaTokens) ?? 0) + " tokens"
                        + (accounting.calibrationEstablished === true
                            ? ", calibrated " + formatTokens(finiteNumber(accounting.calibratedDeltaTokens) ?? 0)
                            : "")
                        + ")";
                if (accounting.calibrationEstablished === true)
                {
                    const provider = typeof accounting.calibrationProvider === "string"
                        ? accounting.calibrationProvider : "";
                    const model = typeof accounting.calibrationModel === "string"
                        ? accounting.calibrationModel : "";
                    const regime = provider !== "" || model !== ""
                        ? " (" + (provider !== "" ? provider : "provider unknown")
                            + (model !== "" ? " / " + model : "") + ")"
                        : "";
                    text += " · provider-calibrated display: scale "
                        + (finiteNumber(accounting.calibrationScale) ?? 0).toFixed(4) + regime
                        + " · calibrated category counts are distribution estimates,"
                        + " never measured token counts";
                }
                estimate.textContent = text;
            }
            else
            {
                const estimated = accounting?.countingIsEstimate === true;
                estimate.textContent =
                    (estimated ? "Estimated token counts are labelled as estimates. "
                               : "Token counts are engine reported. ")
                    + "Context composition comes from the engine's accounting; the browser does not compute it.";
            }
            contentContainer.appendChild(estimate);

            const line = document.createElement("div");
            line.className = "hint";
            line.textContent = "promotions: " + (context.promotionCount ?? 0)
                + " · rebuilds: " + (context.rebuildCount ?? 0)
                + (context.candidateStale === true ? " · candidate stale" : "");
            contentContainer.appendChild(line);
            renderWorkbench(context);

            if (context.lastConstructionFailure !== undefined && context.lastConstructionFailure !== "")
            {
                const failure = document.createElement("div");
                failure.className = "error-text";
                failure.textContent = "last construction failure: " + context.lastConstructionFailure;
                contentContainer.appendChild(failure);
            }
        }

        if (error !== "")
        {
            errorContainer.className = "error-text";
            errorContainer.textContent = error;
        }
        else
        {
            errorContainer.className = "";
            errorContainer.textContent = "";
        }
    }

    return { mount, refresh, load };
}