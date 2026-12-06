import { useState } from "react";
import { Plus, RotateCcw, Trash2, Sparkles } from "lucide-react";
import { SETTING_GROUPS, type SettingDef } from "../generated/settings";
import { useStore, type Page } from "../lib/store";
import { PRESET_NAMES, capView, defsOf, getValue, isOverridden, label, presetChanges, recommendPreset, type PresetName } from "../lib/settings";
import { Badge, Button, Card, Dialog, NumberInput, PageHeader, Row, Select, Slider, TextInput, Toggle, cx } from "../components/ui";
import { ControllersPanel } from "./Controllers";

const PAGE_GROUPS: Record<string, { groups: string[]; title: string; subtitle: string }> = {
  graphics: { groups: ["console", "graphics"], title: "Graphics", subtitle: "Console profile, resolution, upscaling and image quality. A control is enabled only when the installed runtime reports that it supports it." },
  performance: { groups: ["performance"], title: "Performance", subtitle: "GPU selection, memory budgets, shader compilation and worker threads." },
  controls: { groups: ["input"], title: "Controls", subtitle: "Controllers, mouse and keyboard." },
  audio: { groups: ["audio"], title: "Audio", subtitle: "Volume and output device." },
  advanced: { groups: ["advanced", "overlay"], title: "Advanced", subtitle: "Runtime options and the in-game overlay. The overlay is drawn by the runtime; here you only configure it." },
};

function ScopeBar() {
  const { config, scopeValid, setScope, update } = useStore();
  const [dlg, setDlg] = useState<null | "new" | "rename" | "delete">(null);
  const [name, setName] = useState("");
  const profile = scopeValid.kind === "profile" ? config.profiles.find((p) => p.id === scopeValid.id) : null;
  const value = scopeValid.kind === "global" ? "global" : `${scopeValid.kind}:${scopeValid.id}`;
  const game = scopeValid.kind === "game" ? config.games.find((g) => g.id === scopeValid.id) : null;
  return (
    <div className="mb-5 flex flex-wrap items-center gap-3 rounded-2xl border border-ink-700/70 bg-ink-850 px-4 py-3">
      <span className="text-fog-400">Editing</span>
      <select
        value={value}
        onChange={(e) => {
          const v = e.target.value;
          setScope(v === "global" ? { kind: "global" } : v.startsWith("profile:") ? { kind: "profile", id: v.slice(8) } : { kind: "game", id: v.slice(5) });
        }}
        className="h-9 rounded-xl border border-ink-600 bg-ink-800 px-3 outline-none focus:border-accent"
      >
        <option value="global">Global defaults</option>
        {config.profiles.length > 0 && (
          <optgroup label="Custom profiles">
            {config.profiles.map((p) => (
              <option key={p.id} value={`profile:${p.id}`}>
                {p.name}
              </option>
            ))}
          </optgroup>
        )}
        {config.games.length > 0 && (
          <optgroup label="Per-application overrides">
            {config.games.map((g) => (
              <option key={g.id} value={`game:${g.id}`}>
                {g.name}
              </option>
            ))}
          </optgroup>
        )}
      </select>
      <span className="text-[13px] text-fog-400">
        {scopeValid.kind === "global" && "Applies to every application unless a profile or the application overrides it."}
        {profile && "A named profile; assign it to applications in the Applications page."}
        {game && "Overrides for this application only. Unmarked values are inherited."}
      </span>
      <div className="ml-auto flex gap-2">
        <Button size="sm" onClick={() => { setName(""); setDlg("new"); }}>
          <Plus size={14} /> New profile
        </Button>
        {profile && (
          <>
            <Button size="sm" onClick={() => { setName(profile.name); setDlg("rename"); }}>Rename</Button>
            <Button size="sm" variant="danger" onClick={() => setDlg("delete")}>
              <Trash2 size={14} /> Delete
            </Button>
          </>
        )}
      </div>
      {(dlg === "new" || dlg === "rename") && (
        <Dialog
          title={dlg === "new" ? "New custom profile" : "Rename profile"}
          onClose={() => setDlg(null)}
          footer={
            <>
              <Button onClick={() => setDlg(null)}>Cancel</Button>
              <Button
                variant="primary"
                disabled={!name.trim()}
                onClick={() => {
                  const trimmed = name.trim().slice(0, 80);
                  if (dlg === "new") {
                    const id = `p${crypto.randomUUID().replace(/-/g, "").slice(0, 12)}`;
                    update((c) => void c.profiles.push({ id, name: trimmed, settings: {} }));
                    setScope({ kind: "profile", id });
                  } else if (profile) {
                    update((c) => void (c.profiles.find((p) => p.id === profile.id)!.name = trimmed));
                  }
                  setDlg(null);
                }}
              >
                {dlg === "new" ? "Create" : "Rename"}
              </Button>
            </>
          }
        >
          <p className="mb-3 text-fog-400">{dlg === "new" ? "A profile starts empty and inherits the global defaults. Settings you change while it is selected are stored in it." : ""}</p>
          <TextInput value={name} onChange={setName} className="w-full" placeholder="Profile name" />
        </Dialog>
      )}
      {dlg === "delete" && profile && (
        <Dialog
          title="Delete profile"
          tone="bad"
          onClose={() => setDlg(null)}
          footer={
            <>
              <Button onClick={() => setDlg(null)}>Cancel</Button>
              <Button
                variant="danger"
                onClick={() => {
                  update((c) => {
                    c.profiles = c.profiles.filter((p) => p.id !== profile.id);
                    c.games.forEach((g) => {
                      if (g.profileId === profile.id) g.profileId = null;
                    });
                  });
                  setScope({ kind: "global" });
                  setDlg(null);
                }}
              >
                Delete profile
              </Button>
            </>
          }
        >
          Delete "{profile.name}"? Applications that use it fall back to the global defaults.
        </Dialog>
      )}
    </div>
  );
}

function Bindings({ def, disabled, value, onChange }: { def: SettingDef; disabled: boolean; value: Record<string, string>; onChange: (v: Record<string, string>) => void }) {
  const [action, setAction] = useState("");
  const [input, setInput] = useState("");
  const entries = Object.entries(value);
  return (
    <div className="w-80">
      {entries.length === 0 && <p className="mb-2 text-[13px] text-fog-400">No custom bindings.</p>}
      {entries.map(([a, b]) => (
        <div key={a} className="mb-1 flex items-center gap-2 text-[13px]">
          <span className="flex-1 truncate font-mono">{a}</span>
          <span className="text-fog-400">to</span>
          <span className="flex-1 truncate font-mono">{b}</span>
          <button disabled={disabled} aria-label={`Remove ${def.title} ${a}`} onClick={() => { const n = { ...value }; delete n[a]; onChange(n); }} className="rounded p-1 text-fog-400 hover:text-bad disabled:opacity-40">
            <Trash2 size={14} />
          </button>
        </div>
      ))}
      <div className="mt-2 flex gap-2">
        <TextInput value={action} onChange={setAction} disabled={disabled} placeholder="action" className="w-28" mono />
        <TextInput value={input} onChange={setInput} disabled={disabled} placeholder="button / key" className="w-28" mono />
        <Button size="sm" disabled={disabled || !action.trim() || !input.trim()} onClick={() => { onChange({ ...value, [action.trim()]: input.trim() }); setAction(""); setInput(""); }}>
          Add
        </Button>
      </div>
    </div>
  );
}

function SettingRow({ def }: { def: SettingDef }) {
  const { caps, effective, layer, scopeValid, setSetting, clearOverride, hw } = useStore();
  const v = capView(caps, def.key);
  const val = getValue(effective, def);
  const cap = v.cap;
  const off = !v.supported;
  const overridden = scopeValid.kind !== "global" && isOverridden(layer, def);
  const set = (x: unknown) => setSetting(def.key, x);

  let control: React.ReactNode = null;
  const reportedValues = cap?.values;
  if (def.type === "boolean") {
    control = <Toggle checked={val === true} onChange={set} disabled={off} />;
  } else if (def.control === "bindings") {
    control = <Bindings def={def} disabled={off} value={(val as Record<string, string>) ?? {}} onChange={set} />;
  } else if (def.control === "metrics") {
    const allowed = def.itemEnum!.filter((m) => !reportedValues || reportedValues.includes(m));
    const sel = (val as string[]) ?? [];
    control = (
      <div className="grid w-96 grid-cols-2 gap-x-4 gap-y-1">
        {allowed.map((m) => (
          <label key={m} className={cx("flex items-center gap-2 text-[13px]", off && "cursor-not-allowed")}>
            <input type="checkbox" disabled={off} checked={sel.includes(m)} onChange={(e) => set(e.target.checked ? [...sel, m] : sel.filter((x) => x !== m))} className="accent-accent" />
            {def.labels?.[m] ?? m}
          </label>
        ))}
      </div>
    );
  } else if (def.enum) {
    const opts = def.enum.filter((o) => !reportedValues || reportedValues.includes(o)).map((o) => ({ value: String(o), label: def.type === "string" ? label(def, o) : `${o}${def.unit ?? ""}` }));
    control = <Select value={String(val)} options={opts} disabled={off} onChange={(s) => set(def.type === "string" ? s : Number(s))} />;
  } else if (def.control === "adapter") {
    const names = (reportedValues as string[] | undefined) ?? hw?.gpus.filter((g) => !g.isSoftware).map((g) => g.name) ?? [];
    control = <Select value={String(val)} options={[{ value: "", label: "(none chosen)" }, ...names.map((n) => ({ value: n, label: n }))]} disabled={off} onChange={set} width="w-80" />;
  } else if (reportedValues?.length) {
    // The runtime lists the choices of a free-form setting (an adapter, a key, ...): offer exactly those.
    const asNumber = def.type === "integer" || def.type === "number";
    control = <Select value={String(val)} options={reportedValues.map((o) => ({ value: String(o), label: `${o}${asNumber ? (def.unit ?? "") : ""}` }))} disabled={off} onChange={(s) => set(asNumber ? Number(s) : s)} />;
  } else if (def.type === "string") {
    control = <TextInput value={String(val)} onChange={set} disabled={off} />;
  } else if (def.control === "slider") {
    const min = cap?.range?.min ?? def.min ?? 0;
    const max = cap?.range?.max ?? def.max ?? 100;
    const step = cap?.range?.step ?? (def.type === "integer" ? 1 : 0.1);
    control = <Slider value={Number(val)} min={min} max={max} step={step} unit={def.unit} onChange={set} disabled={off} />;
  } else {
    control = <NumberInput value={Number(val)} min={cap?.range?.min ?? def.min} max={cap?.range?.max ?? def.max} unit={def.unit} onChange={set} disabled={off} />;
  }

  const badges = (
    <>
      {overridden && <Badge tone="accent">{scopeValid.kind === "game" ? "Overridden" : "In profile"}</Badge>}
      {v.supported && cap?.requiresRestart && <span title="The launcher passes settings to the runtime when it starts a game, so a change applies from the next launch."><Badge tone="warn">Applies at next launch</Badge></span>}
      {v.supported && cap?.live && <Badge tone="ok">Applies live</Badge>}
    </>
  );
  return (
    <Row label={def.title} hint={def.description} disabledReason={off ? v.reason : undefined} badges={badges}>
      <div className="flex items-center gap-3">
        {overridden && (
          <button title="Use the inherited value" aria-label={`Reset ${def.title} to inherited`} onClick={() => clearOverride(def.key)} className="rounded-lg p-1.5 text-fog-400 hover:bg-ink-700 hover:text-fog-100">
            <RotateCcw size={14} />
          </button>
        )}
        {control}
      </div>
    </Row>
  );
}

function PresetPanel() {
  const { caps, hw, applyPreset, scopeValid, effective } = useStore();
  const [note, setNote] = useState<string | null>(null);
  const rec = recommendPreset(hw);
  const current = String(effective.performance?.preset ?? "custom");
  const scopeText = scopeValid.kind === "global" ? "the global defaults" : scopeValid.kind === "profile" ? "this profile" : "this application's overrides";
  const apply = (p: PresetName) => {
    const n = applyPreset(p);
    setNote(n ? `Applied "${p}": ${n} setting${n === 1 ? "" : "s"} changed in ${scopeText}.` : `Nothing applied: the installed runtime supports none of the settings this preset changes.`);
  };
  return (
    <Card className="mb-5">
      <div className="flex items-start justify-between gap-6">
        <div>
          <h3 className="font-display text-base font-semibold">Presets</h3>
          <p className="mt-1 max-w-xl text-[13px] text-fog-400">A preset changes only settings the runtime supports, and only when you press Apply. Your own values are never replaced in the background. Recorded choice: <span className="text-fog-100">{current}</span>.</p>
        </div>
        <div className="flex gap-2">
          {PRESET_NAMES.map((p) => {
            const n = presetChanges(p, caps).length;
            return (
              <Button key={p} disabled={n === 0} title={n === 0 ? "Not supported by the installed runtime yet" : `${n} settings`} onClick={() => apply(p)}>
                {p[0].toUpperCase() + p.slice(1)}
              </Button>
            );
          })}
          <Button disabled title="Custom is simply what you get by changing settings yourself">Custom</Button>
        </div>
      </div>
      <div className="mt-4 flex items-center justify-between gap-4 rounded-xl bg-ink-800 px-4 py-3">
        <div className="flex items-center gap-3 text-[13px]">
          <Sparkles size={16} className="text-accent-400" />
          {rec ? (
            <span>
              Suggestion for this hardware: <b className="text-fog-100">{rec.preset}</b>. <span className="text-fog-400">{rec.why} This is a rule of thumb based on dedicated video memory only.</span>
            </span>
          ) : (
            <span className="text-fog-400">No hardware adapter information is available for a suggestion.</span>
          )}
        </div>
        {rec && (
          <Button size="sm" disabled={presetChanges(rec.preset, caps).length === 0} onClick={() => apply(rec.preset)}>
            Apply suggestion
          </Button>
        )}
      </div>
      {note && <p className="mt-3 text-[13px] text-fog-300">{note}</p>}
    </Card>
  );
}

export function SettingsPage({ page }: { page: Exclude<Page, "home" | "games" | "diagnostics" | "updates" | "settings"> }) {
  const cfg = PAGE_GROUPS[page];
  const { caps } = useStore();
  return (
    <div className="page-in">
      <PageHeader title={cfg.title} subtitle={cfg.subtitle} />
      {caps && !caps.report && (
        <div className="mb-5 rounded-2xl border border-warn/30 bg-warn/10 px-4 py-3 text-[13px] text-warn">
          The runtime did not provide a capability report, so every setting below is disabled. {caps.message}
        </div>
      )}
      {page === "controls" && <ControllersPanel />}
      <ScopeBar />
      {page === "performance" && <PresetPanel />}
      {cfg.groups.map((g) => {
        const title = SETTING_GROUPS.find((x) => x.id === g)!.title;
        return (
          <Card key={g} className="mb-5">
            {cfg.groups.length > 1 && <h3 className="mb-1 font-display text-base font-semibold">{title}</h3>}
            {defsOf(g).filter((d) => !d.developerOnly).map((d) => (
              <SettingRow key={d.key} def={d} />
            ))}
          </Card>
        );
      })}
    </div>
  );
}
