"use strict";
/* Editing for the lists of the App section (requirements, bugs, roadmap). The changes go to app_<list>_changes.json. */

/** fields: [{ key, label, type: "text" | "long" | "date" | "select", options, required, suggestions, value(item) }]. onSaved runs after every change. */
function itemEditor({ list, name, fields, onSaved }) {
  const dialog = el("dialog"), form = el("form"), title = el("h2"), error = el("p", null, "bad"), inputs = {};
  let editing = null, armed = false;
  title.id = "editorTitle"; dialog.setAttribute("aria-labelledby", title.id); error.setAttribute("role", "alert");
  form.append(title);
  for (const f of fields) {
    const label = el("label", f.label, "f"), input = el(f.type === "select" ? "select" : f.type === "long" ? "textarea" : "input");
    if (f.type === "select") input.append(...f.options.map((o) => option(o, o)));
    else if (f.type !== "long") input.type = f.type;
    if (f.max) input.maxLength = f.max;
    input.required = !!f.required;
    if (f.suggestions) { const options = el("datalist"); options.id = "suggest-" + f.key; input.setAttribute("list", options.id); label.append(options); f.fill = () => options.replaceChildren(...f.suggestions().map((s) => option(s))); }
    input.name = f.key; inputs[f.key] = input; label.append(input); form.append(label);
  }
  const reset = el("button"), cancel = el("button", "Cancel"), submit = el("button", "Save", "blue"), right = el("span", null, "row"), buttons = el("div", null, "row");
  reset.type = cancel.type = "button"; buttons.style.justifyContent = "space-between";
  right.append(cancel, submit); buttons.append(reset, right); form.append(error, buttons); dialog.append(form); document.body.append(dialog);

  const read = (item, f) => String((f.value ? f.value(item) : item[f.key]) ?? "");
  const resetText = () => (editing?.added ? "Delete" : "Undo all changes");
  async function save(id, values) {
    const j = await post("config_app_item", { list, id, fields: values });
    message(`${j.id} saved`);
  }
  async function attempt(action) {
    try { await action(); dialog.close(); await onSaved(); } catch (e) { error.hidden = false; error.textContent = e.message; }
  }
  form.onsubmit = (event) => {
    event.preventDefault();
    // Only what changed is saved, so that the rest keeps following the list that comes with the console.
    const values = Object.fromEntries(fields.filter((f) => !editing?.id || inputs[f.key].value.trim() !== read(editing, f)).map((f) => [f.key, inputs[f.key].value]));
    if (!Object.keys(values).length) return dialog.close();
    attempt(() => save(editing?.id ?? null, values));
  };
  cancel.onclick = () => dialog.close();
  reset.onclick = () => {
    if (!armed) { armed = true; reset.textContent = "Press again to confirm"; return; }
    attempt(async () => { await post("config_app_item_reset", { list, id: editing.id }); message(`${editing.id}: ${editing.added ? "deleted" : "changes removed"}`); });
  };

  return {
    /** With an item without id (or nothing), it adds a new one with those values filled in. */
    open(item) {
      editing = item ?? null; armed = false; error.hidden = true;
      title.textContent = item?.id ?? `New ${name}`;
      for (const f of fields) { f.fill?.(); inputs[f.key].value = item ? read(item, f) : ""; if (f.type === "select" && !inputs[f.key].value) inputs[f.key].value = f.initial ?? f.options[0]; }
      reset.hidden = !item?.updated; reset.textContent = resetText();
      dialog.showModal();
    },
    /** Change one field without the dialog. */
    async change(id, values) {
      try { await save(id, values); } catch (e) { message(e.message, true); }
      await onSaved();
    },
    button(item) { const b = el("button", "Edit"); b.type = "button"; b.setAttribute("aria-label", "Edit " + item.id); b.onclick = () => this.open(item); return b; },
  };
}
