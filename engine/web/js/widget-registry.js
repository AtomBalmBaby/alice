//
// widget-registry.js — the widget registration and presentation-selection seam
// (Mission 13, Part 01).
//
// Classic is the existing widget collection and appearance. It is organized
// here mechanically under a named base theme: each widget's presentation
// resolves through a registered theme family, and the page composes its panels
// from the same registry. The registry is deliberately small — it records what
// already exists (theme families, widget constructors, page composition) and
// the selection rule Design §3.3 requires: a page default theme family, an
// optional per-widget-instance override, and Classic as the observable
// fallback when a family's presentation for a widget is missing. There is no
// generic framework here; the first real use is the Signal theme family in
// Part 02 and later.
//
// The `app.widgets` contract is unchanged: app.js still assigns every widget
// by name, and every widget's mount/refresh behaviour is unchanged. Only the
// implicit hard-wiring of boot() is replaced by this documented registry.
//

const CLASSIC_THEME = "classic";

const widgetRegistry =
{
    // The registered theme families. Each family maps widget names to the
    // presentation it offers. Classic maps every composed widget to its own
    // identity: its presentation is the widget itself under the base theme.
    families:
    {
        [CLASSIC_THEME]:
        {
            providers: "providers",
            sessions: "sessions",
            projects: "projects",
            source_control: "source_control",
            conversation: "conversation",
            flextool: "flextool",
            current_activity: "current_activity",
            composer: "composer",
            agent: "agent",
            status: "live_status",
            diagnostics: "diagnostics",
            context: "context",
            todo: "todo"
        }
    },

    // The widget constructors each family offers, keyed by theme family and
    // widget name. A family absent from this map offers nothing and falls back.
    widgets:
    {
        [CLASSIC_THEME]:
        {
            providers: "initProviders",
            sessions: "initSessions",
            projects: "initProjects",
            source_control: "initSourceControl",
            conversation: "initConversation",
            flextool: "initFlexTool",
            current_activity: "initCurrentActivity",
            composer: "initComposer",
            agent: "initAgent",
            status: "initLiveStatus",
            diagnostics: "initDiagnostics",
            context: "initContext",
            todo: "initTodo"
        }
    },

    // The page composition: the widgets the standalone page presents, in the
    // order the page constructs them. This order is the page's own contract
    // and is preserved exactly from the previous hard-wired boot().
    page:
    {
        name: "standalone",
        theme: CLASSIC_THEME,
        widgets:
        [
            { name: "providers", body: "providers-body" },
            { name: "sessions", body: "sessions-body" },
            { name: "projects", body: "projects-body" },
            { name: "source_control", body: "source-control-body" },
            { name: "conversation", body: "conversation-body" },
            { name: "flextool", body: "flextool-body" },
            { name: "current_activity", body: "current-activity-body" },
            { name: "composer", body: "composer-body" },
            { name: "agent", body: "agent-body" },
            { name: "status", body: "status-body" },
            { name: "diagnostics", body: "diagnostics-body" },
            { name: "context", body: "context-body" },
            { name: "todo", body: "todo-body" }
        ]
    }
};

// The page-level default theme selection: the family the page's body carries.
function selectedTheme(page = widgetRegistry.page)
{
    return page.theme;
}

// Resolve one widget instance's presentation. A per-instance selection
// overrides the page default; a family that offers no presentation for the
// widget falls back to Classic, and the fallback is reported so it stays
// observable for developers. Never a silent substitution between unrelated
// widget types (Design §3.3).
function resolvePresentation(widgetName, options = {})
{
    const theme = options.theme ?? selectedTheme();
    const widget = widgetRegistry.widgets[theme]?.[widgetName];

    if (widget !== undefined)
        return { widget, theme, fallback: false };

    const fallback = widgetRegistry.widgets[CLASSIC_THEME]?.[widgetName];

    if (fallback !== undefined)
        return { widget: fallback, theme: CLASSIC_THEME, fallback: true, requested: theme };

    return { widget: null, theme, fallback: false, missing: true };
}

// Build every widget the page composes, preserving the page's construction
// order and the app.widgets contract. Each widget is resolved through the
// registry; a missing presentation is reported through the app's notice, never
// silently dropped.
function buildPageWidgets(app, page = widgetRegistry.page)
{
    const widgets = {};

    for (const entry of page.widgets)
    {
        const presentation = resolvePresentation(entry.name, { theme: selectedTheme(page) });

        if (presentation.missing)
        {
            app.notice("widget " + entry.name + ": no registered presentation");
            continue;
        }

        if (presentation.fallback)
            app.notice("widget " + entry.name + ": " + presentation.requested
                + " presentation missing — falling back to " + CLASSIC_THEME);

        const constructor = globalThis[presentation.widget];

        if (typeof constructor !== "function")
        {
            app.notice("widget " + entry.name + ": constructor " + presentation.widget + " is not loaded");
            continue;
        }

        widgets[entry.name] = constructor(app);
    }

    return widgets;
}