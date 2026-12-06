import { useState } from "react";
import { Download, FolderOpen, RefreshCw, RotateCcw, Upload } from "lucide-react";
import { api, pickFile, pickSavePath } from "../lib/api";
import { useStore } from "../lib/store";
import { fmtDate } from "../lib/settings";
import { Button, Card, Dialog, KV, PageHeader, Row, Toggle, Badge } from "../components/ui";

export function UpdatesPage() {
  const { snap, caps } = useStore();
  return (
    <div className="page-in">
      <PageHeader title="Updates" subtitle="Versions of what is installed." />
      <Card className="max-w-xl">
        <KV k="Launcher" v={snap?.launcherVersion ?? "unknown"} mono />
        <KV k="Runtime" v={caps?.report ? `${caps.report.runtime.name} ${caps.report.runtime.version}` : "unknown (no capability report)"} mono />
        {caps?.report?.runtime.commit && <KV k="Runtime commit" v={caps.report.runtime.commit} mono />}
        <KV k="Application framework" v={`Tauri ${snap?.tauriVersion ?? ""}`} mono />
      </Card>
      <Card className="mt-5 max-w-xl">
        <Badge tone="warn">No update check yet</Badge>
        <p className="mt-3 text-fog-300">Project Zero has no update channel at the moment, so the launcher cannot look for newer versions and does not pretend to. New builds are installed by hand.</p>
      </Card>
    </div>
  );
}

export function SettingsPage2() {
  const { config, update, snap, caps, refreshCaps, replaceSnapshot, setError } = useStore();
  const [confirm, setConfirm] = useState<null | "settings" | "all">(null);
  const [msg, setMsg] = useState<string | null>(null);
  const fail = (e: unknown) => setError(String(e));

  return (
    <div className="page-in">
      <PageHeader title="Settings" subtitle="Where the runtime lives and how the configuration file is handled." />
      <Card className="mb-5">
        <h3 className="mb-1 font-display text-base font-semibold">Runtime</h3>
        <Row label="Runtime executable" hint={config.runtime.executablePath ?? "Not set. The launcher starts this program to run games and to ask what it supports."}>
          <div className="flex gap-2">
            <Button
              onClick={async () => {
                const p = await pickFile("Select the Project Zero runtime executable", [{ name: "Executable", extensions: ["exe"] }]).catch(() => null);
                if (p) update((c) => void (c.runtime.executablePath = p));
              }}
            >
              <FolderOpen size={16} /> Choose
            </Button>
            {config.runtime.executablePath && (
              <Button variant="quiet" onClick={() => update((c) => void (c.runtime.executablePath = null))}>
                Clear
              </Button>
            )}
          </div>
        </Row>
        <Row label="Capability report" hint={caps ? (caps.report ? `${caps.report.runtime.name} ${caps.report.runtime.version}, checked ${fmtDate(caps.checkedUtc)}` : caps.message) : "Checking..."}>
          <Button onClick={() => void refreshCaps()}>
            <RefreshCw size={16} /> Check again
          </Button>
        </Row>
      </Card>

      <Card className="mb-5">
        <h3 className="mb-1 font-display text-base font-semibold">Launcher</h3>
        <Row label="Minimize while a game runs" hint="The launcher stays idle in the background and returns when the game ends.">
          <Toggle checked={config.launcher.minimizeWhilePlaying} onChange={(v) => update((c) => void (c.launcher.minimizeWhilePlaying = v))} />
        </Row>
      </Card>

      <Card>
        <h3 className="mb-1 font-display text-base font-semibold">Configuration file</h3>
        <KV k="Location" v={snap?.configPath ?? ""} mono />
        {snap?.loadProblem && <p className="selectable my-2 rounded-xl bg-bad/10 px-3 py-2 text-[13px] text-bad">{snap.loadProblem}</p>}
        {snap?.loadNotes.map((n) => (
          <p key={n} className="selectable py-0.5 text-[13px] text-fog-400">{n}</p>
        ))}
        <div className="mt-4 flex flex-wrap gap-2">
          <Button
            onClick={async () => {
              try {
                const p = await pickSavePath("Export configuration", "project-zero-config.json", [{ name: "JSON", extensions: ["json"] }]);
                if (!p) return;
                await api.exportConfig(p);
                setMsg(`Exported to ${p}`);
              } catch (e) {
                fail(e);
              }
            }}
          >
            <Download size={16} /> Export
          </Button>
          <Button
            onClick={async () => {
              try {
                const p = await pickFile("Import configuration", [{ name: "JSON", extensions: ["json"] }]);
                if (!p) return;
                replaceSnapshot(await api.importConfig(p));
                void refreshCaps();
                setMsg("Imported. The imported file replaced the current configuration.");
              } catch (e) {
                fail(e);
              }
            }}
          >
            <Upload size={16} /> Import
          </Button>
          <Button variant="danger" onClick={() => setConfirm("settings")}>
            <RotateCcw size={16} /> Reset all settings
          </Button>
          <Button variant="danger" onClick={() => setConfirm("all")}>
            <RotateCcw size={16} /> Reset everything
          </Button>
        </div>
        {msg && <p className="selectable mt-3 text-[13px] text-ok">{msg}</p>}
        <p className="mt-3 text-[12px] text-fog-400">Import validates the file against the configuration schema and migrates older versions; an invalid file is rejected and nothing changes.</p>
      </Card>

      {confirm && (
        <Dialog
          title={confirm === "settings" ? "Reset all settings" : "Reset everything"}
          tone="bad"
          onClose={() => setConfirm(null)}
          footer={
            <>
              <Button onClick={() => setConfirm(null)}>Cancel</Button>
              <Button
                variant="danger"
                onClick={async () => {
                  try {
                    replaceSnapshot(await api.resetConfig(confirm));
                    void refreshCaps();
                    setMsg("Configuration reset.");
                  } catch (e) {
                    fail(e);
                  }
                  setConfirm(null);
                }}
              >
                Reset
              </Button>
            </>
          }
        >
          {confirm === "settings"
            ? "Every setting returns to its default: global values, per-game overrides and custom profiles are cleared. Your game library and the runtime location are kept."
            : "The whole configuration returns to defaults, including the game library and the runtime location. Game files are not touched."}
        </Dialog>
      )}
    </div>
  );
}
