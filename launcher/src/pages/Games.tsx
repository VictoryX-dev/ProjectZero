import { useEffect, useState } from "react";
import { FolderOpen, ImagePlus, Plus, Trash2, Check, SlidersHorizontal } from "lucide-react";
import type { Game } from "../generated/config";
import { api, pickFile } from "../lib/api";
import { useStore } from "../lib/store";
import { fmtDate } from "../lib/settings";
import { Badge, Button, Card, Dialog, PageHeader, Row, Select, TextInput, cx } from "../components/ui";

function fileStem(p: string) {
  const base = p.split(/[\\/]/).pop() ?? p;
  return base.replace(/\.[^.]+$/, "");
}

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
  const { config, update, go, setScope, setError } = useStore();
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

  const add = async () => {
    try {
      const p = await pickFile("Select the game executable", [{ name: "Executable", extensions: ["exe"] }, { name: "All files", extensions: ["*"] }]);
      if (!p) return;
      if (config.games.some((g) => g.executablePath.toLowerCase() === p.toLowerCase())) {
        setError("That executable is already in the library.");
        return;
      }
      const id = `g${crypto.randomUUID().replace(/-/g, "").slice(0, 12)}`;
      update((c) => {
        c.games.push({ id, name: fileStem(p).slice(0, 120), executablePath: p, manifestPath: null, artworkPath: null, launchArguments: [], profileId: null, overrides: {}, lastPlayed: null });
        c.selectedGameId = id;
      });
    } catch (e) {
      setError(String(e));
    }
  };

  const patch = (id: string, f: (g: Game) => void) => update((c) => void f(c.games.find((g) => g.id === id)!));

  return (
    <div className="page-in">
      <PageHeader
        title="Games"
        subtitle="Your library holds paths only. Project Zero never copies game files; choose installations you are authorized to run."
        right={
          <Button variant="primary" onClick={add}>
            <Plus size={16} /> Add game
          </Button>
        }
      />
      {config.games.length === 0 ? (
        <Card className="py-14 text-center">
          <p className="font-display text-lg">The library is empty</p>
          <p className="mx-auto mt-1 max-w-md text-fog-400">Add the executable of a game you are authorized to run. You choose the artwork yourself.</p>
          <Button variant="primary" className="mt-5" onClick={add}>
            <Plus size={16} /> Add game
          </Button>
        </Card>
      ) : (
        <div className="grid grid-cols-[300px_1fr] gap-5">
          <div className="space-y-2">
            {config.games.map((g) => (
              <button key={g.id} onClick={() => update((c) => void (c.selectedGameId = g.id))} className={cx("group flex w-full items-center gap-3 rounded-2xl border p-2 text-left transition-colors", g.id === config.selectedGameId ? "border-accent/70 bg-ink-800" : "border-ink-700/70 bg-ink-850 hover:bg-ink-800")}>
                <Art path={g.artworkPath} className="h-14 w-24 shrink-0 rounded-xl" fallback="" />
                <div className="min-w-0 flex-1">
                  <div className="truncate font-medium">{g.name}</div>
                  <div className="truncate text-[12px] text-fog-400">{exists[g.executablePath] === false ? "executable missing" : g.lastPlayed ? `played ${fmtDate(g.lastPlayed.startedUtc)}` : "not played yet"}</div>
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
                  onClick={async () => {
                    const p = await pickFile("Select the game executable", [{ name: "Executable", extensions: ["exe"] }]).catch(() => null);
                    if (p) patch(sel.id, (g) => void (g.executablePath = p));
                  }}
                >
                  <FolderOpen size={16} /> Change
                </Button>
              </Row>
              <Row label="Authorization manifest" hint={sel.manifestPath ?? "Default: next to the executable, named like it with .manifest.json. Without one the first compatibility gate fails."}>
                <div className="flex gap-2">
                  <Button
                    onClick={async () => {
                      const p = await pickFile("Select the authorization manifest", [{ name: "JSON", extensions: ["json"] }]).catch(() => null);
                      if (p) patch(sel.id, (g) => void (g.manifestPath = p));
                    }}
                  >
                    Choose
                  </Button>
                  {sel.manifestPath && (
                    <Button variant="quiet" onClick={() => patch(sel.id, (g) => void (g.manifestPath = null))}>
                      Use default
                    </Button>
                  )}
                </div>
              </Row>
              <Row label="Custom profile" hint="Applied between the global defaults and this game's own overrides.">
                <Select
                  value={sel.profileId ?? ""}
                  options={[{ value: "", label: "None (global defaults)" }, ...config.profiles.map((p) => ({ value: p.id, label: p.name }))]}
                  onChange={(v) => patch(sel.id, (g) => void (g.profileId = v || null))}
                />
              </Row>
              <Row label="Launch arguments" hint="One argument per line, passed to the game after --.">
                <textarea
                  value={sel.launchArguments.join("\n")}
                  rows={2}
                  onChange={(e) => patch(sel.id, (g) => void (g.launchArguments = e.target.value.split("\n").filter((l) => l.length > 0)))}
                  className="w-64 rounded-xl border border-ink-600 bg-ink-800 px-3 py-2 font-mono text-[13px] outline-none focus:border-accent"
                />
              </Row>
              <Row label="Overrides" hint="Settings this game overrides compared with its profile and the global defaults.">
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
          title="Remove game"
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
          Remove "{confirmRemove.name}" from the library? Its per-game settings are forgotten. Game files on disk are not touched.
        </Dialog>
      )}
    </div>
  );
}
