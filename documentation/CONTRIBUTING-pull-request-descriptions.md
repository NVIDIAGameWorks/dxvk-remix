# Merge Request and Pull Request Descriptions

Rules for writing the title and description of a GitLab merge request or a GitHub pull request.

Human and AI reviewers read the same description. It tells them what the diff cannot: why the change exists, what must stay true, what to check, and what was tested.

The readers are experienced engineers who know the project, but not necessarily the changed files. Leave out what such a reader already knows.

## Structure

If the title fully explains a trivial change, omit the explanatory text.

For other changes, start with the high-level idea. Include a section or detail only if it helps a human or AI reviewer understand the change, assess a risk, or verify the result. Leave implementation details in the code unless they affect that judgment.

1. **Summary**, without a heading. Why the change is needed and what behavior changes, in a few sentences. Say whether anything changes with default options. Link the ticket and the `documentation/` file, but state the goal here.
2. **Decisions.** The choices that a reviewer would likely question, one item each, with the reason. Name the rejected alternative when one was considered.
3. **Architecture.** The API changes, and how the change is built: the new or changed components, what each is responsible for, and how they connect to the existing code. Describe the structure, not the files.
4. **Review focus.** Concrete questions and risks for the reviewer to challenge.
5. **Known issues and follow-ups.** Known shortcomings, deliberate exclusions and the work that is planned next.
6. **Testing.** Which functional tests were added and what they cover. Which tests were run outside CI, on which configuration, and the result. Before and after images for an intended image change. Then what was not tested.
7. **Performance.** What was measured, on which scene, settings, GPU and build type, and the numbers before and after with their units. Required for changes to runtime or shader code. When nothing was measured, say so in one line and give the reason.
8. **Template footer** on GitLab: the project's default description template, from "Please don't delete the lines below" on. GitLab fills it in for an MR created on the web page. For an MR created through the API, copy it from the `merge_requests_template` field of the project. Keep its lines, check its items only when done, and leave out the `/draft` quick action unless the MR should be a draft. Put the squash commit message after the footer's last line, in a `text` code block. The footer is always kept, even for a trivial fix.

Format any included parts from 2 to 7 as [collapsible sections](#collapsible-sections), with the part's name as the summary line. Inside, each decision, component, risk or test is a nested collapsible section, so that the reviewer can go through them one by one. A part may start with a short summary in plain words, without identifiers or other technical detail. Leave the summary out when it would state the obvious or repeat a summary line below it. With every section collapsed, the description should fit on about one screen.

## Rules

- Explain why the change is made and what behavior changes. Do not list files or retell the diff.
- State constraints as facts that a reviewer can check, such as "Images are unchanged with the option off." Do not ask the reviewer to accept a conclusion, such as "The indexing is correct."
- Do not write filler or general review instructions, such as "Please review the MR as a whole." or a reading order. The author gives non-obvious review instructions to the reviewer directly.
- Ask for specific feedback. "Is falling back to the legacy path on device loss correct?" is more useful than "Please review carefully."
- State breaking changes, risks and untested paths in a short summary or in a summary line, so that they are visible while everything is collapsed.
- Leave out what the MR page already shows, such as the pipeline status, passing CI tests, commit hashes and the list of changed files.
- Report only tests and measurements that were run, with the command or setup for runs outside CI.
- When the MR changes an image on purpose, add before and after images as an item under Testing. Put them in a two-column table, taken with the same scene, camera and settings.
- Put lasting explanations in `documentation/` or in code comments, and link them with a one-line summary. A reviewer or an agent may not be able to open a link.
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

- The title is `[REMIX-1234] Outcome of the change`, with the Jira ticket when there is one.
- The squash commit message uses the title as its subject line. Its body is plain text that summarizes why and what, because it outlives the MR page.

## For agents

- Read the full diff and the current description before writing.
- Never invent rationale, test results or measurements. Ask the author when the intent is not clear, and mark what is unknown.
- Create or edit an MR only when asked.
