import { useEffect, useState } from "react";
import { FolderOpen, ImagePlus, Plus, Trash2, Check, SlidersHorizontal, ShieldCheck } from "lucide-react";
import type { Game } from "../generated/config";
import { api, pickFile } from "../lib/api";
import { useStore } from "../lib/store";
import { fmtDate, fmtDuration } from "../lib/settings";
import { lastRunView } from "../lib/problems";
import { Badge, Button, Card, Dialog, PageHeader, Row, Select, TextInput, cx } from "../components/ui";

export function Art({ path, className, fallback }: { path: string | null | undefined; className?: string; fallback?: string }) {
  const { artwork } = useStore();
  const url = artwork(path);
  if (url) return <img src={url} alt="" className={cx("object-cover", className)} draggable={false} />;
  return (
    <div className={cx("flex items-end bg-[radial-gradient(120%_90%_at_20%_0%,rgba(139,92,246,0.22),transparent_60%),linear-gradient(160deg,#1b1e26,#101217)] p-3 text-[11px] uppercase tracking-[0.2em] text-fog-500", className)}>
      {fallback ?? "No artwork"}
    </div>
  );
}

export function GamesPage() {
  const { config, update, go, setScope, setError, beginInspect, readiness, showProblem } = useStore();
  const [exists, setExists] = useState<Record<string, boolean>>({});
  const [confirmRemove, setConfirmRemove] = useState<Game | null>(null);
  const sel = config.games.find((g) => g.id === config.selectedGameId) ?? null;

  const pathsKey = config.games.map((g) => g.executablePath).join("|");
  useEffect(() => {
    const list = config.games.map((g) => g.executablePath);
    if (!list.length) return;
    api.checkFiles(list).then((r) => setExists(Object.fromEntries(list.map((p, i) => [p, r[i]])))).catch(() => undefined);
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [pathsKey]);

  // Picking a file starts the inspection; the entry is stored when the user confirms what the runtime found.
  const add = async () => {
    try {
      const p = await pickFile("Select the application's executable", [{ name: "Executable", extensions: ["exe"] }, { name: "All files", extensions: ["*"] }]);
      if (!p) return;
      if (config.games.some((g) => g.executablePath.toLowerCase() === p.toLowerCase())) {
        setError("That executable is already in the library.");
        return;
      }
      beginInspect("add", p);
    } catch (e) {
      setError(String(e));
    }
  };

  const patch = (id: string, f: (g: Game) => void) => update((c) => void f(c.games.find((g) => g.id === id)!));
  const lastRun = sel ? lastRunView(sel.lastPlayed) : null;

  return (
    <div className="page-in">
      <PageHeader
        title="Applications"
        subtitle="Your library holds paths and a fingerprint of each executable only. Project Zero never copies application files; add only applications you are entitled to run."
        right={
          <div className="flex flex-col items-end gap-1">
            <Button variant="primary" onClick={add} disabled={!!readiness}>
              <Plus size={16} /> Add application
            </Button>
            {readiness && <span className="max-w-72 text-right text-[12px] text-warn">{readiness}</span>}
          </div>
        }
      />
      {config.games.length === 0 ? (
        <Card className="py-14 text-center">
          <p className="font-display text-lg">The library is empty</p>
          <p className="mx-auto mt-1 max-w-md text-fog-400">Add the executable of an application you are entitled to run. You choose the artwork yourself.</p>
          <Button variant="primary" className="mt-5" onClick={add} disabled={!!readiness}>
            <Plus size={16} /> Add application
          </Button>
          {readiness && <p className="mt-2 text-[12px] text-warn">{readiness}</p>}
        </Card>
      ) : (
        <div className="grid grid-cols-[300px_minmax(0,1fr)] gap-5">
          <div className="space-y-2">
            {config.games.map((g) => (
              <button key={g.id} onClick={() => update((c) => void (c.selectedGameId = g.id))} className={cx("group flex w-full items-center gap-3 rounded-2xl border p-2 text-left transition-colors", g.id === config.selectedGameId ? "border-accent/70 bg-ink-800" : "border-ink-700/70 bg-ink-850 hover:bg-ink-800")}>
                <Art path={g.artworkPath} className="h-14 w-24 shrink-0 rounded-xl" fallback="" />
                <div className="min-w-0 flex-1">
                  <div className="truncate font-medium">{g.name}</div>
                  <div className="truncate text-[12px] text-fog-400">{exists[g.executablePath] === false ? "executable missing" : g.lastPlayed && lastRunView(g.lastPlayed) ? `played ${fmtDate(g.lastPlayed.startedUtc)}` : "not played yet"}</div>
                </div>
                {g.id === config.selectedGameId && <Check size={16} className="text-accent-400" />}
              </button>
            ))}
          </div>
          {sel && (
            <Card>
              <div className="mb-4 flex items-start gap-5">
                <Art path={sel.artworkPath} className="h-40 w-72 shrink-0 rounded-2xl" />
                <div className="min-w-0 flex-1">
                  <TextInput value={sel.name} onChange={(v) => patch(sel.id, (g) => void (g.name = v.slice(0, 120)))} className="w-full text-lg font-semibold" />
                  <div className="mt-3 flex flex-wrap gap-2">
                    <Button
                      onClick={async () => {
                        const p = await pickFile("Choose artwork", [{ name: "Images", extensions: ["png", "jpg", "jpeg", "webp", "gif", "bmp"] }]).catch(() => null);
                        if (p) patch(sel.id, (g) => void (g.artworkPath = p));
                      }}
                    >
                      <ImagePlus size={16} /> Choose artwork
                    </Button>
                    {sel.artworkPath && (
                      <Button variant="quiet" onClick={() => patch(sel.id, (g) => void (g.artworkPath = null))}>
                        Remove artwork
                      </Button>
                    )}
                    <Button
                      onClick={() => {
                        setScope({ kind: "game", id: sel.id });
                        go("graphics");
                      }}
                    >
                      <SlidersHorizontal size={16} /> Per-game settings
                    </Button>
                  </div>
                </div>
              </div>
              <Row label="Executable" hint={sel.executablePath} disabledReason={exists[sel.executablePath] === false ? "The file was not found at this path." : undefined}>
                <Button
                  disabled={!!readiness}
                  title={readiness ?? undefined}
                  onClick={async () => {
                    const p = await pickFile("Select the application's executable", [{ name: "Executable", extensions: ["exe"] }]).catch(() => null);
                    if (p) beginInspect("change", p, sel.id);
                  }}
                >
                  <FolderOpen size={16} /> Change
                </Button>
              </Row>
              <Row
                label="Confirmed file"
                hint={sel.executableSha256 ? `SHA-256 ${sel.executableSha256.slice(0, 16)}..., confirmed ${fmtDate(sel.addedUtc)}. The runtime only runs this exact file.` : "Not checked yet. The file is checked, and you confirm it, before its first run."}
              >
                <Button disabled={!!readiness || exists[sel.executablePath] === false} title={readiness ?? undefined} onClick={() => beginInspect("verify", sel.executablePath, sel.id)}>
                  <ShieldCheck size={16} /> Verify again
                </Button>
              </Row>
              <Row label="Last run" hint={lastRun ? [fmtDate(sel.lastPlayed?.startedUtc), sel.lastPlayed?.durationSeconds ? fmtDuration(sel.lastPlayed.durationSeconds) : ""].filter(Boolean).join(", ") : "Not played yet."}>
                {lastRun && (
                  <div className="flex items-center gap-2">
                    {lastRun.diagnostic && (
                      <span title="Unverified diagnostic parameters were supplied in the configuration file.">
                        <Badge tone="warn">Diagnostic</Badge>
                      </span>
                    )}
                    <Badge tone={lastRun.tone}>{lastRun.label}</Badge>
                    {lastRun.hasProblem && (
                      <Button size="sm" onClick={() => showProblem(sel.id)}>
                        Show details
                      </Button>
                    )}
                  </div>
                )}
              </Row>
              <Row label="Custom profile" hint="Applied between the global defaults and this application's own overrides.">
                <Select
                  value={sel.profileId ?? ""}
                  options={[{ value: "", label: "None (global defaults)" }, ...config.profiles.map((p) => ({ value: p.id, label: p.name }))]}
                  onChange={(v) => patch(sel.id, (g) => void (g.profileId = v || null))}
                />
              </Row>
              <Row label="Launch arguments" hint="One argument per line, passed to the application after --.">
                <textarea
                  value={sel.launchArguments.join("\n")}
                  rows={2}
                  onChange={(e) => patch(sel.id, (g) => void (g.launchArguments = e.target.value.split("\n").filter((l) => l.length > 0)))}
                  className="w-64 rounded-xl border border-ink-600 bg-ink-800 px-3 py-2 font-mono text-[13px] outline-none focus:border-accent"
                />
              </Row>
              <Row label="Overrides" hint="Settings this application overrides compared with its profile and the global defaults.">
                <Badge tone={Object.keys(sel.overrides ?? {}).length ? "accent" : "mute"}>{Object.values(sel.overrides ?? {}).reduce((n, g) => n + Object.keys(g as object).length, 0)} set</Badge>
              </Row>
              <div className="mt-4 flex justify-end">
                <Button variant="danger" onClick={() => setConfirmRemove(sel)}>
                  <Trash2 size={16} /> Remove from library
                </Button>
              </div>
            </Card>
          )}
        </div>
      )}
      {confirmRemove && (
        <Dialog
          title="Remove application"
          tone="bad"
          onClose={() => setConfirmRemove(null)}
          footer={
            <>
              <Button onClick={() => setConfirmRemove(null)}>Cancel</Button>
              <Button
                variant="danger"
                onClick={() => {
                  update((c) => {
                    c.games = c.games.filter((g) => g.id !== confirmRemove.id);
                    if (c.selectedGameId === confirmRemove.id) c.selectedGameId = c.games[0]?.id ?? null;
                  });
                  setConfirmRemove(null);
                }}
              >
                Remove
              </Button>
            </>
          }
        >
          Remove "{confirmRemove.name}" from the library? Its per-application settings are forgotten. Files on disk are not touched.
        </Dialog>
      )}
    </div>
  );
}
