# Merge Request and Pull Request Descriptions

Tell reviewers what the diff cannot explain. Say why the change is needed, what must stay true, what to check and what was tested.

The readers are experienced engineers who know the project, but not necessarily the changed files. Leave out what such a reader already knows.

## Structure

If the title fully explains a trivial change, omit the explanatory text.

For other changes, start with the high-level idea. Include a section or detail only if it helps a human or AI reviewer understand the change, assess a risk, or verify the result. Leave implementation details in the code unless they affect that judgment.

Keep each section focused on its stated purpose. Introduce concepts where they first appear, without assuming the reader has read another section.

1. **Summary**, without a heading. Write a few sentences that stand on their own. Explain why the change is needed. If behavior changes, say what happened before and what happens now. Say whether anything changes with default options. Mention breaking changes. Leave implementation details, testing and open questions to their respective sections. Link the relevant `documentation/` file.
2. **Key result (optional)**, without a heading. Leave this out by default. Show one comparison directly below the summary only if it demonstrates the main benefit more clearly than the summary alone. For example, use a one-line before-and-after measurement for an optimization, side-by-side images for a visual fix or a short comparison video for a change best seen in motion. Keep the setup and additional results in Testing or Performance.
3. **Known issues, limitations and follow-ups.** Describe known problems and limitations, their impact, deliberate exclusions that reviewers might otherwise question, and any planned follow-up work. Keep this information here without repeating it in the summary. Omit this section when there is nothing relevant to report.
4. **Decisions.** The choices that a reviewer would likely question, one item each, with the reason. Name the rejected alternative when one was considered.
5. **Architecture.** Describe API changes, what each new or changed component does and how it connects to the existing code.
6. **Review focus.** Ask only about architectural decisions, trade-offs or assumptions that require another developer's judgment or expertise. Explain what remains uncertain and why it matters. Omit this section if you have no such questions.
7. **Testing.** Describe the functional tests added and what they cover. Do not repeat a comparison shown as the key result.
   - For each run outside CI, give the command or setup, configuration and result. Quote only the output that helps explain a failure.
   - For intentional visual changes, put before-and-after images in a two-column table. For changes best seen in motion, include short before-and-after videos.
   - Say what remains untested.
8. **Performance.** Required for changes to runtime or shader code. State what was measured and the scene, settings, GPU and build type used. Give before-and-after numbers with units here or as the key result. When nothing was measured, say so in one line and give the reason.
9. **Template footer** on GitLab: the project's default description template, from "Please don't delete the lines below" on. GitLab fills it in for an MR created on the web page. For an MR created through the API, copy it from the `merge_requests_template` field of the project. Keep its lines, check its items only when done, and leave out the `/draft` quick action unless the MR should be a draft. Put the squash commit message after the footer's last line, in a `text` code block. The footer is always kept, even for a trivial fix.

Format any included parts from 3 to 8 as [collapsible sections](#collapsible-sections). Give each decision, component, risk or test its own nested collapsible section. A part may start with a short summary in plain words, without identifiers or other technical detail. Leave the summary out when it would state the obvious or repeat a summary line below it. With every section collapsed, the description should fit on about one screen.

## Rules

- Read the full diff and the current description before writing.
- Describe the final change. Leave out the sequence of commits, temporary solutions and problems that only existed during development. Do not retell the diff.
- State constraints as facts that a reviewer can check, such as "Images are unchanged with the option off." Do not ask the reviewer to accept a conclusion, such as "The indexing is correct."
- Investigate correctness questions yourself before asking a reviewer. Read the relevant code and documentation, and write or run tests where appropriate. If you cannot establish the answer, explain what you checked and what prevents you from resolving it. Do not turn missing validation into a review request.
- Do not write filler or general review instructions, such as "Please review the MR as a whole." or a reading order. The author gives non-obvious review instructions to the reviewer directly.
- Do not repeat CI results or other information already visible on the MR or PR page, such as commit hashes and the list of changed files.
- Report only tests and measurements that were run.
- Never invent rationale, test results or measurements. Ask the author when the intent is not clear, and mark what is unknown.
- Put lasting explanations in `documentation/` or in code comments, and link them with a one-line summary.
- Update the description after a push that changes behavior, test results or scope.

## Collapsible sections

The summary line of an item is all the reader sees until they expand it, so write it as a short blurb that states the point, not as a label. The identifiers, values and reasons go inside. The summary line of a part is only its name, such as `Decisions` or `Architecture`.

````markdown
<details>
<summary>Architecture</summary>

Remix API 0.6.12 appends the functions for retained instances, and changes no struct or sType.

<details>
<summary>The four new functions return a failure while the option is off</summary>

- `SceneInstanceAdd`, `SceneInstanceUpdate`, `SceneInstanceRemove` and `UpdateMaterial` follow `AddWaterDisturbance`.
- ...

</details>

</details>
````

- Do not use a Markdown heading for a part. Its summary line is the heading.
- Keep the empty lines after `</summary>` and before `</details>`, including between nested closing tags. Without them, the Markdown inside is shown as plain text.
- Markdown is not rendered in the summary line. Use `<b>` and `<code>` there.
- Leave sections collapsed by default. Do not use `<details open>`.
- The syntax and these rules are the same on GitLab and GitHub.

## Title and squash commit message

- State the outcome in the title. When there is a Jira ticket, prefix the title with its ID, as in `[REMIX-1234] Outcome of the change`. Do not link the ticket in the description.
- The squash commit message uses the title as its subject line. Its body summarizes what changed and why in plain text.
