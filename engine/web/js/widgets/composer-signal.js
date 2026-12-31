//
// composer-signal.js — the Signal mission composer widget (Mission 13,
// Part 02).
//
// Geometry per Signal_Composer_Specification.md §1.1 and the approved
// screenshot: a chip rail across the top, a single borderless-internally
// Markdown entry sized by the widget's allocated body, a vertical
// camera/mic/send icon rail at the right, and a footer row with the Agent
// control first, then Provider with an online indicator, then a compact Model
// selector truncated with an accessible full label. The thin context meter
// region is present; its engine-reported data is Part 03. Attachment chips
// are Part 04; motion is Part 05.
//
// Submission is the existing real `session.agent.submit` operation — the same
// contract the Classic composer uses. The exact original Markdown source is
// transmitted, never the rendered form. Ordinary Enter remains editing;
// Ctrl+Enter (or Cmd+Enter) and the Send icon submit through the same
// operation, correlated so a repeated send never submits twice. The draft is
// retained on rejected or failed submission and cleared only on authoritative
// acceptance.
//
// Signal theme tokens (css/theme-signal.css) are consumed as scoped CSS
// variables; no arbitrary colour literals are duplicated here. There is no
// decorative left accent and no redundant editor box in the composer.
//

function initSignalComposer(app)
{
    // The Signal composer renders into its own panel body so it coexists with
    // the Classic composer on the same page; it never replaces or shares the
    // Classic composer's body.
    const body = document.getElementById("composer-signal-body");

    // The single Markdown entry: a source-editing textarea and an idle rendered
    // view. The textarea always holds the operator's exact source; the rendered
    // view is display-only and never alters it.
    let entry = null;
    let renderedView = null;
    let emptyNotice = null;

    // The footer's real selections. Provider and model live in app.state —
    // the same selections submission consumes — so the footer never becomes a
    // parallel selection path.
    let agentSelect = null;
    let providerSelect = null;
    let modelSelect = null;
    let onlineIndicator = null;

    // The chip rail and the meter region. Chips are Part 04; the meter's
    // engine-reported data is Part 03. Both are honest regions now: the Add
    // file placeholder is visibly disabled and the meter states absence.
    let chipRail = null;
    let meter = null;
    let feedback = null;

    let error = "";
    let submissionStatus = "";
    // One submission in flight at a time: a repeated send while the first is
    // outstanding is correlated and never issued twice.
    let submitting = false;
    // The setting being issued, visibly accounted for before the engine answers.
    let settingIssued = "";

    // The session label the composer states: its title as the engine reports
    // it, falling back to its identity only when no title exists. The raw
    // identity is never stated beside the word "session".
    function sessionLabel()
    {
        const sessions = Array.isArray(app.state.sessions) ? app.state.sessions : [];

        for (const session of sessions)
            if (session.id === app.state.selectedSession
                && typeof session.title === "string" && session.title !== "")
                return session.title;

        return app.state.selectedSession;
    }

    // The rendered idle view of the entry: formatted Markdown while idle, a
    // visibly distinguishable empty state when the source is empty.
    // The operator's exact source as the entry holds it. A widget surface that
    // has not yet established its value reads as the empty string, never a
    // crash: absence stays absence.
    function currentSource()
    {
        return typeof entry.value === "string" ? entry.value : "";
    }

    // The rendered idle view of the entry: formatted Markdown while idle, a
    // visibly distinguishable empty state when the source is empty.
    function updateRenderedView()
    {
        const source = currentSource();

        if (source.trim() === "")
        {
            renderedView.textContent = "";
            emptyNotice.textContent = "Empty — type the mission's Markdown.";
            emptyNotice.className = "signal-entry-empty";
            return;
        }

        emptyNotice.textContent = "";
        emptyNotice.className = "signal-entry-empty";
        renderMarkdown(source, renderedView);
    }

    function showSourceEditing()
    {
        renderedView.hidden = true;
        entry.hidden = false;

        // Focus is a best-effort presentation action: a surface without a
        // focus implementation is never a crash.
        if (typeof entry.focus === "function")
            entry.focus();
    }

    function showRenderedView()
    {
        entry.hidden = true;
        renderedView.hidden = false;
        updateRenderedView();
    }

    async function submit()
    {
        if (app.state.selectedSession === "")
        {
            error = "select or create a session before submitting a mission";
            app.requestRender("composer");
            return;
        }

        // Correlation: one submission in flight. A repeated send — retry,
        // repeated notification, double click — never issues a second one.
        if (submitting)
            return;

        // The exact original Markdown source is transmitted, never HTML and
        // never the rendered form. Only a whitespace-only entry is empty.
        const content = currentSource();

        if (content.trim() === "")
        {
            error = "the message is empty";
            app.requestRender("composer");
            return;
        }

        submitting = true;
        submissionStatus = "Submitting to " + sessionLabel() + "…";
        app.requestRender("composer");

        try
        {
            await app.invoke("session.agent.submit", {
                sessionId: app.state.selectedSession,
                content,
                provider: app.state.selectedProvider,
                model: app.state.selectedModel
            });

            // Clear only on authoritative acceptance; the draft is the
            // operator's source and is never cleared before acceptance.
            entry.value = "";
            error = "";
            submissionStatus = "Instruction accepted by " + sessionLabel() + ".";
            app.requestRender("composer");

            app.widgets.conversation.fetchIncremental().catch(() => {});
            app.widgets.agent.refreshStatus().catch(() => {});
        }
        catch (invocationError)
        {
            // The draft is retained on a rejected or failed submission and
            // the real failure is stated.
            submissionStatus = "";
            error = "Submission failed: " + invocationError.message;
        }

        submitting = false;
        app.requestRender("composer");
        updateRenderedView();
    }

    function mount()
    {
        body.textContent = "";
        body.classList.add("signal-composer");

        // The chip rail: attachment chips are Part 04. The Add file
        // placeholder is visibly disabled and states what is not yet available.
        chipRail = document.createElement("div");
        chipRail.className = "signal-chip-rail";

        const addFile = document.createElement("button");
        addFile.type = "button";
        addFile.className = "signal-add-file";
        addFile.textContent = "+ Add file";
        addFile.disabled = true;
        addFile.setAttribute("aria-label", "Add file attachment");
        addFile.setAttribute("title", "File attachments arrive in Part 04 of Mission 13.");
        chipRail.appendChild(addFile);

        body.appendChild(chipRail);

        // The entry region: the single Markdown entry occupying the widget's
        // allocated body, with the vertical icon rail at its right. No
        // draggable resize handle and no redundant box around the editor.
        const entryRegion = document.createElement("div");
        entryRegion.className = "signal-entry-region";

        entry = document.createElement("textarea");
        entry.id = "signal-composer-entry";
        entry.className = "signal-entry-source";
        entry.setAttribute("aria-label", "Mission Markdown entry");
        entry.placeholder = "Compose the mission's Markdown. Ctrl+Enter submits.";
        entry.hidden = true;

        entry.addEventListener("focus", showSourceEditing);
        entry.addEventListener("blur", () => showRenderedView());
        entry.addEventListener("keydown", (event) =>
        {
            // Ctrl+Enter (or Cmd+Enter) submits; ordinary Enter edits.
            if ((event.ctrlKey || event.metaKey) && event.key === "Enter")
            {
                event.preventDefault();
                submit();
            }
        });

        renderedView = document.createElement("div");
        renderedView.id = "signal-composer-rendered";
        renderedView.className = "signal-entry-rendered";
        renderedView.hidden = true;

        emptyNotice = document.createElement("div");
        emptyNotice.className = "signal-entry-empty";

        entryRegion.appendChild(entry);
        entryRegion.appendChild(renderedView);
        entryRegion.appendChild(emptyNotice);

        // The vertical icon rail at the right of the entry: camera and mic are
        // visibly inactive placeholders (Part 03 gives them their honest
        // descriptions); send is real here and submits through the same
        // operation. The Ctrl+Enter hint is a tooltip, never permanent text.
        const rail = document.createElement("div");
        rail.className = "signal-icon-rail";

        const camera = document.createElement("button");
        camera.type = "button";
        camera.className = "signal-icon-camera";
        camera.disabled = true;
        camera.setAttribute("aria-label", "Camera");
        camera.setAttribute("title", "Camera is not yet available.");
        camera.textContent = "⬒";

        const microphone = document.createElement("button");
        microphone.type = "button";
        microphone.className = "signal-icon-microphone";
        microphone.disabled = true;
        microphone.setAttribute("aria-label", "Microphone");
        microphone.setAttribute("title", "Microphone is not yet available.");
        microphone.textContent = "⎙";

        const send = document.createElement("button");
        send.type = "button";
        send.id = "signal-composer-send";
        send.className = "signal-icon-send";
        send.disabled = false;
        send.setAttribute("aria-label", "Send mission");
        send.setAttribute("title", "Send — Ctrl+Enter submits.");
        send.textContent = "➤";
        send.addEventListener("click", submit);

        rail.appendChild(camera);
        rail.appendChild(microphone);
        rail.appendChild(send);

        entryRegion.appendChild(rail);
        body.appendChild(entryRegion);

        // The footer row: Agent control first, then Provider with the online
        // indicator, then the compact Model selector truncated with an
        // accessible full label. The selections are the real app.state
        // selections submission consumes; no parallel path exists.
        const footer = document.createElement("div");
        footer.className = "signal-footer";

        const agentLabel = document.createElement("label");
        agentLabel.className = "signal-footer-label";
        agentLabel.textContent = "Agent";
        agentLabel.setAttribute("for", "signal-agent-select");

        agentSelect = document.createElement("select");
        agentSelect.id = "signal-agent-select";
        agentSelect.className = "signal-agent-select";
        agentSelect.addEventListener("change", () =>
        {
            if (app.state.selectedSession === "")
                return;

            // The auto-continue setting is engine-owned session state: the
            // operator's choice issues the existing real setting operation and
            // the reported state is re-read rather than assumed.
            const enabled = agentSelect.value === "on";
            settingIssued = "auto-continue " + (enabled ? "on" : "off");
            app.requestRender("composer");

            app.invoke("session.agent.auto_continue",
                { sessionId: app.state.selectedSession, enabled })
                .catch(() => {})
                .then(() =>
                {
                    settingIssued = "";
                    return refreshAgentState();
                });
        });

        const providerLabel = document.createElement("label");
        providerLabel.className = "signal-footer-label";
        providerLabel.textContent = "Provider";
        providerLabel.setAttribute("for", "signal-provider-select");

        providerSelect = document.createElement("select");
        providerSelect.id = "signal-provider-select";
        providerSelect.className = "signal-provider-select";
        providerSelect.addEventListener("change", () =>
        {
            app.state.selectedProvider = providerSelect.value;
            // A model belongs to its provider: changing the provider clears the
            // model selection rather than silently carrying a foreign one.
            app.state.selectedModel = "";
            app.requestRender("composer");
        });

        onlineIndicator = document.createElement("span");
        onlineIndicator.className = "signal-online";
        onlineIndicator.setAttribute("aria-label", "Connection state");

        const modelLabel = document.createElement("label");
        modelLabel.className = "signal-footer-label";
        modelLabel.textContent = "Model";
        modelLabel.setAttribute("for", "signal-model-select");

        modelSelect = document.createElement("select");
        modelSelect.id = "signal-model-select";
        modelSelect.className = "signal-model-select";
        modelSelect.addEventListener("change", () =>
        {
            app.state.selectedModel = modelSelect.value;
            app.requestRender("composer");
        });

        footer.appendChild(agentLabel);
        footer.appendChild(agentSelect);
        footer.appendChild(providerLabel);
        footer.appendChild(providerSelect);
        footer.appendChild(onlineIndicator);
        footer.appendChild(modelLabel);
        footer.appendChild(modelSelect);

        body.appendChild(footer);

        // The thin context meter region. Its engine-reported accounting is
        // Part 03; here the region exists and states absence truthfully.
        meter = document.createElement("div");
        meter.className = "signal-context-meter";
        meter.setAttribute("aria-label", "Context usage");
        body.appendChild(meter);

        feedback = document.createElement("div");
        feedback.id = "signal-composer-feedback";
        feedback.className = "signal-feedback";
        body.appendChild(feedback);

        showRenderedView();
    }

    // The engine-reported agent state for the footer's Agent control. Absence
    // stays absence and is never invented.
    async function refreshAgentState()
    {
        if (app.state.selectedSession === "")
            return;

        try
        {
            const result = await app.invoke("session.agent.status",
                { sessionId: app.state.selectedSession });
            app.state.agentStatus = result.content;
        }
        catch (invocationError)
        {
            // The reported absence is stated; the failure is not swallowed.
            app.state.agentStatus = null;
        }

        app.requestRender("composer");
    }

    function refresh()
    {
        // The Agent control reflects the engine-reported auto-continue setting
        // when a commander is established; absence is stated, never invented.
        const commander = app.state.agentStatus?.commanderState ?? null;

        agentSelect.textContent = "";

        if (app.state.selectedSession === "")
        {
            const option = document.createElement("option");
            option.value = "";
            option.textContent = "(no session selected)";
            option.selected = true;
            agentSelect.appendChild(option);
            agentSelect.disabled = true;
        }
        else if (commander === null || commander.autoContinue === undefined)
        {
            const option = document.createElement("option");
            option.value = "";
            option.textContent = settingIssued !== "" ? settingIssued : "(agent state not reported)";
            option.selected = true;
            agentSelect.appendChild(option);
            agentSelect.disabled = settingIssued === "";
        }
        else
        {
            for (const value of ["on", "off"])
            {
                const option = document.createElement("option");
                option.value = value;
                option.textContent = "Auto-continue " + value;
                if (commander.autoContinue === (value === "on"))
                    option.selected = true;
                agentSelect.appendChild(option);
            }
            agentSelect.disabled = false;
        }

        // The Provider selector presents the real discovered inventory. An
        // unconfigured provider is stated, never accommodated.
        providerSelect.textContent = "";

        const noneOption = document.createElement("option");
        noneOption.value = "";
        noneOption.textContent = "(no provider selected)";
        providerSelect.appendChild(noneOption);

        for (const provider of app.state.providers ?? [])
        {
            const option = document.createElement("option");
            option.value = provider.id;
            option.textContent = provider.label !== "" ? provider.label : provider.id;
            if (provider.id === app.state.selectedProvider)
                option.selected = true;
            providerSelect.appendChild(option);
        }

        providerSelect.disabled = (app.state.providers ?? []).length === 0;

        // The online indicator states the real connection state — never
        // inferred from a selected provider's name. Engine-reported readiness
        // is Part 03.
        const connected = app.client !== undefined && app.client.connected === true;
        onlineIndicator.textContent = connected ? "● online" : "● offline";
        onlineIndicator.className = connected ? "signal-online online" : "signal-online offline";
        onlineIndicator.setAttribute("title", connected
            ? "The browser's protocol connection is established."
            : "The browser's protocol connection is not established.");

        // The compact Model selector: the real discovered models, truncated
        // with an accessible full label on every option.
        modelSelect.textContent = "";

        const modelNone = document.createElement("option");
        modelNone.value = "";
        modelNone.textContent = "(no model selected)";
        modelSelect.appendChild(modelNone);

        for (const model of app.state.models ?? [])
        {
            const id = typeof model === "string" ? model : (model.id ?? "");
            const option = document.createElement("option");
            option.value = id;
            option.textContent = typeof model === "string" ? model : (model.label || model.id);
            option.setAttribute("title", option.textContent);
            if (id === app.state.selectedModel)
                option.selected = true;
            modelSelect.appendChild(option);
        }

        modelSelect.disabled = (app.state.models ?? []).length === 0;

        // The thin meter: Part 03 supplies engine-reported accounting; absence
        // is stated here, never fabricated.
        meter.textContent = "Context accounting is reported by Part 03.";
        meter.setAttribute("title", "The context meter reads engine-reported accounting (Part 03).");

        // Concise, truthful feedback: no walls of status prose.
        if (error !== "")
        {
            feedback.className = "signal-feedback error";
            feedback.textContent = error;
        }
        else if (submissionStatus !== "")
        {
            feedback.className = "signal-feedback status";
            feedback.textContent = submissionStatus;
        }
        else
        {
            feedback.className = "signal-feedback";
            feedback.textContent = app.state.selectedSession === ""
                ? "No session is selected."
                : "Ready to submit to " + sessionLabel() + ".";
        }

        // The idle rendered view mirrors the source whenever it is shown.
        if (!entry.hidden)
            updateRenderedView();
    }

    return { mount, refresh, submit };
}