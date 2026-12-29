// context.js — native engine context projection dashboard.
//
// The operational surface is mounted once and always visible: the two equal-sized
// circular donut charts (active and candidate), the savings line, the source
// retention strategy dropdown, the independently composable strategy checkboxes
// and the Promote candidate button. Every diagnostic section — detailed
// accounting, strategy effectiveness and recovery — stays available in collapsed
// sections underneath, so everything necessary to operate the workbench fits on
// screen simultaneously.
//
// The chart elements are created once at mount and updated in place on every
// render: periodic rendering never recreates, moves or removes them, so the
// charts never flicker. The engine's own accounting is presented; the browser
// computes no composition and never invents a measurement.
//
// This widget only presents settled session.context state and posts existing
// session.rebuild, session.promote and session.optimize operations. Every
// checkbox or dropdown change automatically requests candidate recalculation;
// the active projection is untouched until the operator promotes, and the
// existing candidate remains visible while a recalculation is in progress.
//
// Physical context capacity, occupied tokens and the effective admission budget
// are three distinct reported quantities and are never conflated. Where the
// engine established no capacity, absence is stated: no measurement is fabricated
// and no chart proportion is invented.

function initContext(app)
{
    const body = document.getElementById("context-body");

    let error = "";
    let errorContainer = null;
    let promotionStatus = "idle";
    let promotionBaseline = 0;
    // The session the loaded context belongs to, so a session change resets
    // browser-local experimental selections and re-synchronizes the controls
    // from the engine's authoritative report.
    let loadedSession = null;

    // The stable skeleton, created once at mount: the charts, the savings line,
    // the operational controls and the three collapsed diagnostic sections.
    // Rendering updates these elements in place; it never replaces them.
    let activeChart = null;
    let candidateChart = null;
    let reductionLine = null;
    let computeStateLine = null;
    let retentionSelect = null;
    let strategyChecks = [];
    let promoteButton = null;
    let workbenchStatusContainer = null;
    let workbenchStatus = "";
    let accountingContainer = null;
    let effectivenessContainer = null;

    // Whether the constructed candidate is currently promotable: it exists, is
    // fresh, has an established capacity and is not mirroring the active
    // context. The Promote candidate button is disabled otherwise.
    let promoteAvailable = false;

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

    // Promotion is the explicit Promote candidate button: a distinct, separate
    // safe-boundary decision that never happens implicitly.
    async function promoteCandidate()
    {
        promotionBaseline = app.state.context?.promotionCount ?? 0;
        setPromotionStatus("pending");

        try
        {
            await app.invoke("session.promote", { sessionId: app.state.selectedSession });
            await load();
            const promoted = (app.state.context?.promotionCount ?? 0) > promotionBaseline;
            setPromotionStatus(promoted ? "confirmed" : "pending");
        }
        catch (invocationError)
        {
            error = invocationError.message;
            setPromotionStatus("rejected");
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

            // A session change: browser-local experimental selections are not
            // authoritative for another session. The new session's engine report
            // stands, and the controls re-synchronize from it.
            if (loadedSession !== null && loadedSession !== app.state.selectedSession)
            {
                candidateRetentionMode = null;
                candidateStrategies = null;
                workbenchStatus = "";
            }
            loadedSession = app.state.selectedSession;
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
        let invocationFailure = null;
        try
        {
            await app.invoke(operation, { sessionId: app.state.selectedSession });
            error = "";
        }
        catch (invocationError)
        {
            invocationFailure = invocationError.message;
        }
        // The reload never clears an invocation error prematurely: the failure
        // stands until a successful operation supersedes it.
        await load();
        if (invocationFailure !== null)
        {
            error = invocationFailure;
            app.requestRender("context");
        }
    }

    // The mutually exclusive source retention modes, in the order the engine
    // documents them. Only one applies at a time.
    const RETENTION_MODES = [
        "consolidate-overlapping",
        "replace-superseded",
        "retain-oldest",
        "retain-historical",
        "replace-fresh"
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
    // A short explanatory tooltip for each source retention mode, so every
    // dropdown option explains itself.
    const RETENTION_MODE_TOOLTIPS =
    {
        "consolidate-overlapping": "Retains the smallest set of retained ranges whose union covers the same source lines; an acquisition fully covered by another is excluded without duplicate bytes.",
        "replace-superseded": "Retains only acquisitions observing the latest observed source version of a source; earlier-version acquisitions are excluded as historical snapshots.",
        "retain-oldest": "Retains the oldest acquisition of each source and excludes later overlapping acquisitions; the retained snapshot may describe an older version and is labelled historical.",
        "retain-historical": "Retains every historical acquisition exactly as committed and applies no supersession exclusion; every retained acquisition is labelled historical.",
        "replace-fresh": "Acquires each eligible source file fresh through the existing file.read capability and replaces the historical source acquisitions in the candidate with that fresh evidence. An established acquisition is reused while its fingerprint remains current."
    };

    // A short explanatory tooltip for each exclusion strategy.
    const STRATEGY_TOOLTIPS =
    {
        excludeSupersededFileReads: "Excludes a source read whose retained range is superseded by a later read of the same source, aware of the read ranges.",
        excludeRedundantToolResults: "Excludes a tool result whose content duplicates an already-retained result.",
        excludeRepeatedDirectoryListings: "Excludes a directory listing repeated from an already-retained listing of the same directory.",
        excludeObsoleteDiagnostics: "Excludes diagnostics that no longer correspond to the current state of their source.",
        excludeSettledHistoricalReasoning: "Excludes reasoning from settled interactions whose conclusions are already retained.",
        excludeHistoricalSourceSnapshots: "Excludes source snapshots describing an older source version than the retained current one.",
        excludeConsolidatedSourceRanges: "Excludes an acquisition whose retained range is fully covered by another retained acquisition of the same source."
    };

    // The experimental candidate controls the operator has chosen. They apply to an
    // independently constructed candidate only: they never alter the active
    // projection and never implicitly promote. Null means the engine's configured
    // policy stands and no experimental choice has been made — absence is stated,
    // never invented as a setting.
    let candidateRetentionMode = null;
    let candidateStrategies = null;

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

        let invocationFailure = null;

        try
        {
            const result = await app.invoke("session.context.policy", arguments);
            error = "";

            if (result.content?.recalculationAccepted === true)
                workbenchStatus = "candidate recalculation requested under the experimental "
                    + "policy; the engine is constructing a new candidate. The active "
                    + "projection is untouched and no promotion was performed";
            else if (result.content?.recalculationRetained === true)
                workbenchStatus = typeof result.content?.recalculationRefusal === "string"
                    ? result.content.recalculationRefusal
                    : "a candidate construction is already in progress; the requested "
                      + "policy is retained and will be evaluated when it settles";
            else if (typeof result.content?.recalculationRefusal === "string")
                workbenchStatus = result.content.recalculationRefusal;
            else
                workbenchStatus = "the experimental policy was set; recalculation was not requested";
        }
        catch (invocationError)
        {
            invocationFailure = invocationError.message;
            workbenchStatus = "";
        }

        // The reload presents the authoritative state but never clears an
        // invocation error prematurely: the failure stands until a successful
        // operation supersedes it.
        await load();

        if (invocationFailure !== null)
        {
            error = invocationFailure;
            app.requestRender("context");
            return;
        }

        // The requested, evaluating and refused states are stated as the engine
        // reports them after the reload.
        const evaluation = app.state.context?.candidateEvaluation ?? null;

        if (evaluation !== null && evaluation.state === "evaluating")
            workbenchStatus += "; the engine reports candidate evaluation in progress";
        else if (evaluation !== null && evaluation.state === "failed")
            workbenchStatus += "; the engine reports candidate evaluation failed";

        app.requestRender("context");
    }

    // One chart: a stable container holding a heading and one SVG element. The
    // container and SVG are created once; rendering replaces only the drawn
    // content inside them, so the chart never moves, disappears or flickers.
    function makeChart(datasetChart)
    {
        const chart = document.createElement("div");
        chart.className = "context-donut";
        chart.dataset.chart = datasetChart;
        const heading = document.createElement("div");
        heading.className = "context-donut-title";
        chart.appendChild(heading);

        // The chart is an SVG element in the SVG namespace: an ordinary HTML
        // element named svg has no intrinsic size and paints nothing, which is
        // how the charts were absent while the accounting was present.
        const svg = svgElement("svg",
            { viewBox: "0 0 220 220", role: "img" });
        chart.appendChild(svg);

        return { chart, heading, svg };
    }

    function mount()
    {
        const content = document.createElement("div");
        content.className = "context-content";

        // The operational surface: charts, savings line and controls. Mounted
        // once, always visible, updated in place on every render.
        const charts = document.createElement("div");
        charts.className = "context-donuts";
        activeChart = makeChart("active");
        candidateChart = makeChart("candidate");
        charts.appendChild(activeChart.chart);
        charts.appendChild(candidateChart.chart);
        content.appendChild(charts);

        reductionLine = document.createElement("div");
        reductionLine.className = "context-reduction";
        content.appendChild(reductionLine);
        // The candidate calculation state indicator: stated as the engine
        // reports it, updated in place with the rest of the operational surface.
        computeStateLine = document.createElement("div");
        computeStateLine.className = "context-compute-state";
        content.appendChild(computeStateLine);

        const workbench = document.createElement("section");
        workbench.className = "context-workbench";

        const note = document.createElement("div");
        note.className = "hint";
        note.textContent = "Experimental settings apply to an independently constructed candidate only. They never alter the active projection and never implicitly promote it. Promotion remains the separate safe-boundary control. All accounting and policy evaluation stay engine-owned; this surface is a control and presentation surface only. No forced summarization is performed.";
        workbench.appendChild(note);

        const modeLabel = document.createElement("label");
        modeLabel.textContent = "Source retention strategy: ";
        retentionSelect = document.createElement("select");

        for (const mode of RETENTION_MODES)
        {
            const option = document.createElement("option");
            option.value = mode;
            option.textContent = mode;
            option.title = RETENTION_MODE_TOOLTIPS[mode] ?? "";
            retentionSelect.appendChild(option);
        }

        // Every dropdown change automatically recalculates the candidate.
        retentionSelect.addEventListener("change", () =>
        {
            candidateRetentionMode = retentionSelect.value;
            applyCandidatePolicy(true);
        });

        modeLabel.appendChild(retentionSelect);
        workbench.appendChild(modeLabel);

        const grid = document.createElement("div");
        grid.className = "context-strategy-grid";
        strategyChecks = [];

        for (const strategy of COMPOSABLE_STRATEGIES)
        {
            const label = document.createElement("label");
            const check = document.createElement("input");
            check.type = "checkbox";
            // Every checkbox change automatically recalculates the candidate.
            check.addEventListener("change", () =>
            {
                candidateStrategies = candidateStrategies ?? {};
                candidateStrategies[strategy.key] = check.checked;
                applyCandidatePolicy(true);
            });
            label.textContent = strategy.label;
            label.title = STRATEGY_TOOLTIPS[strategy.key] ?? "";
            label.appendChild(check);
            grid.appendChild(label);
            strategyChecks.push({ key: strategy.key, check });
        }

        workbench.appendChild(grid);

        promoteButton = document.createElement("button");
        promoteButton.className = "context-promote";
        promoteButton.textContent = "Promote candidate";
        promoteButton.addEventListener("click", () =>
        {
            if (promoteButton.disabled || promotionStatus === "pending")
                return;
            promoteCandidate();
        });
        workbench.appendChild(promoteButton);
        // The context log download: an icon button delivering the CSV log of
        // everything the engine reports, especially the information the
        // current candidate decision uses.
        const downloadButton = document.createElement("button");
        downloadButton.className = "context-download";
        downloadButton.title = "Download a CSV context log of the engine's reported context, especially the information the current candidate decision uses.";

        // The download icon: a downward arrow into a tray, drawn inline so the
        // button carries the icon without any icon dependency.
        const icon = svgElement("svg",
            { viewBox: "0 0 24 24", class: "context-download-icon", "aria-hidden": "true" });
        addSvgElement(icon, "path",
            { d: "M12 4 V16", fill: "none", stroke: "currentColor",
              "stroke-width": "2", "stroke-linecap": "round" });
        addSvgElement(icon, "path",
            { d: "M7 11 L12 16 L17 11", fill: "none", stroke: "currentColor",
              "stroke-width": "2", "stroke-linecap": "round", "stroke-linejoin": "round" });
        addSvgElement(icon, "path",
            { d: "M4 20 H20", fill: "none", stroke: "currentColor",
              "stroke-width": "2", "stroke-linecap": "round" });
        downloadButton.appendChild(icon);
        downloadButton.appendChild(document.createTextNode("Context log (CSV)"));
        downloadButton.addEventListener("click", () => downloadContextLog());
        workbench.appendChild(downloadButton);

        workbenchStatusContainer = document.createElement("div");
        workbenchStatusContainer.className = "hint";
        workbench.appendChild(workbenchStatusContainer);

        content.appendChild(workbench);
        body.appendChild(content);

        // All diagnostic information stays available in collapsed sections
        // underneath, so the operational surface always fits on screen.
        const accounting = document.createElement("details");
        accounting.className = "context-accounting";
        const accountingSummary = document.createElement("summary");
        accountingSummary.textContent = "Detailed accounting";
        accounting.appendChild(accountingSummary);
        accountingContainer = document.createElement("div");
        accounting.appendChild(accountingContainer);
        body.appendChild(accounting);

        const effectiveness = document.createElement("details");
        effectiveness.className = "context-effectiveness";
        const effectivenessSummary = document.createElement("summary");
        effectivenessSummary.textContent = "Strategy effectiveness";
        effectiveness.appendChild(effectivenessSummary);
        effectivenessContainer = document.createElement("div");
        effectiveness.appendChild(effectivenessContainer);
        body.appendChild(effectiveness);

        const recovery = document.createElement("details");
        recovery.className = "context-recovery";
        const recoverySummary = document.createElement("summary");
        recoverySummary.textContent = "Recovery and diagnostics";
        recovery.appendChild(recoverySummary);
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

    // Redraw one stable chart in place. The container and SVG persist; only the
    // drawn content inside is replaced, so the chart never moves, disappears or
    // flickers across renders. The physical ring is drawn as unused capacity in
    // dark grey; every accounted category is drawn as its own coloured arc
    // proportional to the established physical capacity, so the arcs never
    // exceed the ring. The centre states occupied tokens over the total capacity
    // and the utilization percentage.
    function drawChart(chart, label, summaryValue, candidate, stale)
    {
        chart.heading.textContent = label;
        chart.svg.setAttribute("aria-label", label + " context chart");

        // Replace only the drawn content; the SVG element itself persists.
        chart.svg.textContent = "";

        const data = capacityFor(summaryValue);
        const circumference = 2 * Math.PI * RING_RADIUS;

        // The ring itself: unused capacity in dark grey. It is always drawn, so
        // the two charts are always visibly present as equal-sized circles.
        addSvgElement(chart.svg, "circle",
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

                const arc = addSvgElement(chart.svg, "circle",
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
                    const reservedArc = addSvgElement(chart.svg, "circle",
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

            addCenterText(chart.svg, 91, formatTokens(data.consumed), "context-center-value");
            addCenterText(chart.svg, 108, "/ " + formatTokens(data.capacity), "context-center-total");
            addCenterText(chart.svg, 125, occupiedPercent.toFixed(1) + "%", "context-center-percent");
        }
        else
        {
            // No established physical capacity: the absence is stated. No occupied
            // proportion, no utilization percentage and no capacity are invented.
            addCenterText(chart.svg, 100, "Capacity", "context-center-value");
            addCenterText(chart.svg, 117, "not established", "context-center-total");
        }

        if (candidate)
        {
            const unavailable = summaryValue === null || summaryValue === undefined
                || stale || data === null;
            let centreLabel = unavailable ? (stale ? "Stale" : "Unavailable") : "Promote";
            if (!unavailable)
            {
                if (promotionStatus === "pending") centreLabel = "Pending";
                if (promotionStatus === "rejected") centreLabel = "Rejected";
                if (promotionStatus === "confirmed") centreLabel = "Promoted";
            }

            if (!unavailable)
            {
                addSvgElement(chart.svg, "circle",
                    { cx: "110", cy: "110", r: "49", fill: "none",
                      stroke: "var(--panel-border)", "stroke-width": "3" });
                addSvgElement(chart.svg, "circle",
                    { cx: "110", cy: "110", r: "49", fill: "none", stroke: "#ffb86c",
                      "stroke-width": "4", transform: "rotate(-90 110 110)" });
            }
            addCenterText(chart.svg, 147, centreLabel, "context-center-promote");
        }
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

    // The collapsed diagnostic sections: the engine's detailed accounting and
    // the strategy effectiveness reporting. Every figure is the engine's report;
    // the browser computes no accounting.
    function renderDiagnostics(context)
    {
        accountingContainer.textContent = "";
        effectivenessContainer.textContent = "";

        if (app.state.selectedSession === "")
        {
            const hint = document.createElement("div");
            hint.className = "hint";
            hint.textContent = "No session is selected.";
            accountingContainer.appendChild(hint);
            return;
        }

        if (context === null || context === undefined)
        {
            const hint = document.createElement("div");
            hint.className = "hint";
            hint.textContent = "Context information has not been loaded yet.";
            accountingContainer.appendChild(hint);
            return;
        }

        // Candidate freshness is the engine's own report and is stated regardless
        // of whether a selection policy was reported.
        const freshness = document.createElement("div");
        freshness.className = "hint";
        const reported = finiteNumber(context.candidateEvaluation?.potentialReductionTokens);
        freshness.textContent = "candidate freshness: "
            + (context.candidateStale === true
                ? "stale — it does not incorporate information committed since its construction"
                : "fresh")
            + (reported === null
                ? " | potential reduction: not reported"
                : (reported < 0
                    ? " | projected context increase: " + formatTokens(-reported)
                      + " estimated tokens"
                    : " | potential reduction " + formatTokens(reported)
                      + " estimated tokens"));
        accountingContainer.appendChild(freshness);

        const activeCapacity = capacityFor(context.active);
        const candidateCapacity = capacityFor(context.candidate);
        const evaluation = context.candidateEvaluation ?? null;
        const mirrors = evaluation !== null && evaluation.candidateMirrorsActive === true;

        // The engine's automatic lifecycle, stated as the engine holds it. During
        // a recalculation the existing candidate remains displayed; this states
        // that it is being updated and is replaced atomically only when a newer
        // valid candidate becomes available.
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
        accountingContainer.appendChild(status);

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

        accountingContainer.appendChild(quantities);

        // The chart legend is the engine's accounting, not browser math.
        const activeAccounting = context.active?.accounting ?? null;
        const categories = activeAccounting !== null
            && activeAccounting.calibrationEstablished === true
            && Array.isArray(activeAccounting.calibratedCategoryBreakdown)
            ? activeAccounting.calibratedCategoryBreakdown
            : (activeAccounting?.categoryBreakdown ?? []);

        if (Array.isArray(categories) && categories.length > 0)
            accountingContainer.appendChild(drawLegend(categories, activeCapacity));
        else
        {
            const breakdown = document.createElement("div");
            breakdown.className = "hint";
            breakdown.textContent =
                "Category breakdown unavailable: no established active context projection.";
            accountingContainer.appendChild(breakdown);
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
                    + (model !== "" ? " / " + model : "") + ")" : "";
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
        accountingContainer.appendChild(estimate);

        const line = document.createElement("div");
        line.className = "hint";
        line.textContent = "promotions: " + (context.promotionCount ?? 0)
            + " · rebuilds: " + (context.rebuildCount ?? 0)
            + (context.candidateStale === true ? " · candidate stale" : "");
        accountingContainer.appendChild(line);

        if (context.lastConstructionFailure !== undefined && context.lastConstructionFailure !== "")
        {
            const failure = document.createElement("div");
            failure.className = "error-text";
            failure.textContent = "last construction failure: " + context.lastConstructionFailure;
            accountingContainer.appendChild(failure);
        }

        // Strategy effectiveness: policy identities, per-strategy exclusion
        // statistics and the measured construction cost.
        const policies = context.selectionPolicy ?? null;

        if (policies === null)
        {
            const hint = document.createElement("div");
            hint.className = "hint";
            hint.textContent =
                "Selection policy has not been reported by the engine for this session.";
            effectivenessContainer.appendChild(hint);
            return;
        }

        const identities = document.createElement("div");
        identities.className = "hint";
        identities.textContent =
            "active policy: " + (policies.activePolicyIdentity || "(none reported)")
            + " | candidate policy: " + (policies.candidatePolicyIdentity || "(none)")
            + " | configured: " + (policies.configuredPolicyIdentity || "(not reported)")
            + " | experimental candidate policy: "
            + (policies.experimentalCandidatePolicyEstablished === true ? "established" : "not established");
        effectivenessContainer.appendChild(identities);

        const modeLine = document.createElement("div");
        modeLine.className = "hint";
        modeLine.textContent = "source retention mode in effect: "
            + (policies.sourceRetentionMode || "(not reported)")
            + " | promotion pressure " + (policies.promotionPressurePercent ?? "not reported")
            + "% | churn bound " + (policies.promotionChurnBound ?? "not reported");
        effectivenessContainer.appendChild(modeLine);

        effectivenessContainer.appendChild(exclusionTable("Active", policies.activeExclusions));
        effectivenessContainer.appendChild(exclusionTable("Candidate", policies.candidateExclusions));

        effectivenessContainer.appendChild(costLine("Active", policies.activeConstructionCost));
        effectivenessContainer.appendChild(costLine("Candidate", policies.candidateConstructionCost));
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

    // The candidate calculation state, stated as the engine reports it: the
    // engine reports no calculation progress percentage, so none is invented —
    // the reported state stands and the engine's reported percentages
    // accompany it. "current" states the constructed candidate is the one the
    // decision rests on; "computing" states a recalculation is in progress and
    // the retained candidate stays displayed.
    function computeStateText(context, evaluation, mirrors)
    {
        if (context === null || context === undefined)
            return "candidate calculation: not loaded";

        if (context.candidateStale === true)
            return "candidate calculation: stale — it does not incorporate information committed since its construction";

        if (evaluation === null)
            return "candidate calculation: not evaluated";

        const utilization = finiteNumber(evaluation.utilizationPercent);

        if (evaluation.state === "evaluating")
            return "candidate calculation: computing"
                + (utilization !== null ? " (utilization " + utilization.toFixed(1) + "%)" : "")
                + " — the retained candidate stays displayed until the new candidate settles";

        if (evaluation.state === "failed")
            return "candidate calculation: failed"
                + (typeof evaluation.reason === "string" && evaluation.reason !== "" ? " — " + evaluation.reason : "");

        if (mirrors || evaluation.state === "below-threshold")
            return "candidate calculation: current (mirrors active, below the evaluation threshold)";

        const activeCapacity = capacityFor(context.active);
        const reduction = finiteNumber(evaluation.potentialReductionTokens);

        if (reduction !== null && activeCapacity !== null && activeCapacity.consumed > 0)
            return "candidate calculation: current ("
                + (Math.abs(reduction) / activeCapacity.consumed * 100).toFixed(1)
                + "% " + (reduction < 0 ? "increase" : "reduction") + ")";

        return "candidate calculation: current";
    }

    // The download: the engine owns the CSV context log. The widget posts the
    // engine's session.context.log operation and delivers exactly the log the
    // engine produced — the browser computes no accounting and assembles no log.
    async function downloadContextLog()
    {
        if (app.state.selectedSession === "")
        {
            error = "select a session first";
            app.requestRender("context");
            return;
        }

        let csv = "";

        try
        {
            const result = await app.invoke("session.context.log",
                                           { sessionId: app.state.selectedSession });
            csv = typeof result.content?.csv === "string" ? result.content.csv : "";
            error = "";
        }
        catch (invocationError)
        {
            error = invocationError.message;
            app.requestRender("context");
            return;
        }

        if (typeof Blob === "function" && typeof URL !== "undefined"
            && typeof URL.createObjectURL === "function"
            && document.body !== undefined)
        {
            const blob = new Blob([csv], { type: "text/csv" });
            const url = URL.createObjectURL(blob);
            const anchor = document.createElement("a");
            anchor.href = url;
            anchor.download = "context-log-" + (app.state.selectedSession || "session") + ".csv";
            anchor.appendChild(document.createTextNode("download"));
            document.body.appendChild(anchor);
            anchor.click();
            anchor.remove();

            if (typeof URL.revokeObjectURL === "function")
                URL.revokeObjectURL(url);

            workbenchStatus = "the engine's CSV context log was delivered as a file download";
        }
        else
        {
            workbenchStatus = "the engine's CSV context log was retrieved; this surface cannot deliver a file download";
        }

        app.requestRender("context");
    }

    function refresh()
    {
        const context = app.state.context ?? null;
        const evaluation = context?.candidateEvaluation ?? null;
        const mirrors = evaluation !== null && evaluation.candidateMirrorsActive === true;
        // The candidate calculation state indicator: stated as the engine
        // reports it. No calculation progress percentage is invented; the
        // reported state and the engine's reported percentages accompany it.
        computeStateLine.textContent = computeStateText(context, evaluation, mirrors);

        const stateClass = context === null ? "idle"
            : context.candidateStale === true ? "stale"
            : evaluation === null ? "idle"
            : evaluation.state === "evaluating" ? "computing"
            : evaluation.state === "failed" ? "failed"
            : "current";
        computeStateLine.className = "context-compute-state " + stateClass;

        // The charts are drawn in place into their stable elements. The active
        // chart always renders; the candidate chart renders the constructed
        // candidate, which remains visible during a recalculation, or mirrors
        // the active context below the evaluation threshold.
        drawChart(activeChart, "Active context", context?.active ?? null, false, false);

        promoteAvailable = false;

        if (mirrors)
        {
            // The mirrored candidate is not a promotable candidate: the promote
            // control is unavailable for it.
            drawChart(candidateChart, "Candidate context (mirrors active)",
                      context?.active ?? null, false, false);
        }
        else
        {
            drawChart(candidateChart, "Candidate context", context?.candidate ?? null,
                      true, context?.candidateStale === true);

            promoteAvailable = context !== null
                && context.candidate !== null && context.candidate !== undefined
                && context.candidateStale !== true
                && capacityFor(context.candidate) !== null
                && app.state.selectedSession !== "";
        }

        // The savings line: the engine-reported reduction when it reports one,
        // otherwise the difference of the two reported projections. A negative
        // difference is a projected context increase, stated as such; the
        // increase is never concealed as zero reduction.
        const activeCapacity = capacityFor(context?.active ?? null);
        const candidateCapacity = capacityFor(context?.candidate ?? null);

        if (evaluation === null && context?.active && context?.candidate
            && activeCapacity !== null && candidateCapacity !== null)
        {
            const delta = activeCapacity.consumed - candidateCapacity.consumed;
            const tokens = Math.abs(delta);
            const percent = activeCapacity.consumed > 0
                ? tokens / activeCapacity.consumed * 100 : 0;
            reductionLine.textContent = (delta < 0 ? "Projected context increase: "
                                                  : "Potential reduction: ")
                + formatTokens(tokens) + " tokens / " + percent.toFixed(1) + "%";
        }
        else if (context?.active && evaluation !== null)
        {
            const reported = finiteNumber(evaluation.potentialReductionTokens) ?? 0;
            const tokens = Math.abs(reported);
            const percent = activeCapacity !== null && activeCapacity.consumed > 0
                ? tokens / activeCapacity.consumed * 100 : 0;
            reductionLine.textContent = (reported < 0 ? "Projected context increase: "
                                                  : "Potential reduction: ")
                + formatTokens(tokens) + " tokens / " + percent.toFixed(1) + "%";
        }
        else
        {
            reductionLine.textContent = "";
        }

        // The controls reflect the engine's authoritative candidate settings, so
        // the surface never claims a setting the engine does not hold. An
        // unreported setting is left as presented rather than invented.
        const policies = context?.selectionPolicy ?? null;

        if (policies !== null && typeof policies.candidateSourceRetentionMode === "string")
            retentionSelect.value = policies.candidateSourceRetentionMode;
        // The dropdown's tooltip states the mode currently selected.
        const selectedOption = Array.from(retentionSelect.children)
            .find((option) => option.value === retentionSelect.value);
        retentionSelect.title = selectedOption?.title ?? "";

        if (policies !== null)
            for (const entry of strategyChecks)
            {
                const reported = policies["candidate"
                    + entry.key.charAt(0).toUpperCase() + entry.key.slice(1)];

                if (typeof reported === "boolean")
                    entry.check.checked = reported;
            }

        // The Promote candidate button is enabled only for a promotable, fresh,
        // non-mirrored candidate: promotion is a distinct operator decision at
        // the safe boundary and never happens implicitly.
        promoteButton.disabled = !promoteAvailable || promotionStatus === "pending";

        workbenchStatusContainer.textContent = workbenchStatus;

        renderDiagnostics(context);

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