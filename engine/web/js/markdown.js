//
// markdown.js — a small, safe, local Markdown rendering facility (Mission 13,
// Part 02, decision D2).
//
// The repository had no Markdown rendering facility anywhere; this is the
// smallest appropriate addition: a local module with no remote dependency. It
// renders ordinary Markdown — paragraphs, emphasis, strong, inline code,
// fenced code blocks and headings — into DOM nodes built exclusively through
// createElement and createTextNode. No HTML string is ever produced or parsed:
// every source character is escaped into text nodes, so raw HTML, script tags
// and any injected markup are displayed as literal text and can never execute.
//
// Rendering is display-only. It never alters the operator's source: the exact
// original Markdown is what a submission transmits, never the rendered form.
//

// Render one inline Markdown run (**strong**, *emphasis*, `code`) into an
// element as text nodes only. Unrecognised markers remain literal escaped text.
function appendInlineMarkdown(source, element)
{
    const pattern = /(\*\*[^*]+\*\*|\*[^*]+\*|`[^`]+`)/g;
    let index = 0;

    for (;;)
    {
        const match = pattern.exec(source);

        if (match === null)
            break;

        if (match.index > index)
            element.appendChild(document.createTextNode(source.slice(index, match.index)));

        const token = match[0];

        if (token.startsWith("**"))
        {
            const strong = document.createElement("strong");
            strong.appendChild(document.createTextNode(token.slice(2, -2)));
            element.appendChild(strong);
        }
        else if (token.startsWith("`"))
        {
            const code = document.createElement("code");
            code.appendChild(document.createTextNode(token.slice(1, -1)));
            element.appendChild(code);
        }
        else
        {
            const emphasis = document.createElement("em");
            emphasis.appendChild(document.createTextNode(token.slice(1, -1)));
            element.appendChild(emphasis);
        }

        index = match.index + token.length;
    }

    if (index < source.length)
        element.appendChild(document.createTextNode(source.slice(index)));
}

// Render one block line into the container as escaped text nodes.
function renderMarkdownBlock(line, container)
{
    const heading = /^#{1,6}\s+(.*)$/.exec(line);

    if (heading !== null)
    {
        const element = document.createElement("p");
        element.className = "markdown-heading markdown-heading-" + heading[0].match(/^#+/)[0].length;
        appendInlineMarkdown(heading[1], element);
        container.appendChild(element);
        return;
    }

    const listItem = /^[-*+]\s+(.*)$/.exec(line);

    if (listItem !== null)
    {
        const element = document.createElement("p");
        element.className = "markdown-list-item";
        appendInlineMarkdown(listItem[1], element);
        container.appendChild(element);
        return;
    }

    const element = document.createElement("p");
    element.className = "markdown-paragraph";
    appendInlineMarkdown(line, element);
    container.appendChild(element);
}

// Render Markdown source into a container element. Existing content is
// replaced; the source itself is never modified. Raw HTML and script content
// are escaped into text and displayed literally — never executed.
function renderMarkdown(source, container)
{
    container.textContent = "";

    const lines = String(source).split(/\r?\n/);
    let inCodeBlock = false;
    let codeLines = [];

    const flushCode = () =>
    {
        const block = document.createElement("pre");
        block.className = "markdown-code-block";
        block.appendChild(document.createTextNode(codeLines.join("\n")));
        container.appendChild(block);
        codeLines = [];
    };

    for (const line of lines)
    {
        if (inCodeBlock)
        {
            if (/^\s*```/.test(line))
            {
                flushCode();
                inCodeBlock = false;
            }
            else
            {
                codeLines.push(line);
            }
            continue;
        }

        if (/^\s*```/.test(line))
        {
            inCodeBlock = true;
            codeLines = [];
            continue;
        }

        if (line.trim() === "")
            continue;

        renderMarkdownBlock(line, container);
    }

    // An unterminated code fence is rendered as its collected code, never lost.
    if (inCodeBlock)
        flushCode();
}