import { useState } from "react";
import { Copy, Loader2 } from "lucide-react";
import { api } from "../lib/api";
import { useStore } from "../lib/store";
import { detailsText, describeProblem } from "../lib/problems";
import { fmtBytes, fmtDuration } from "../lib/settings";
import { Badge, Button, Dialog, KV } from "./ui";

/**
 * The one dialog for a run that did not start or ended with an error: a plain title, what happened and
 * what can be done, with the technical facts folded away under "Details".
 */
export function ProblemDialog() {
  const { problem, clearProblem, config, beginInspect } = useStore();
  const [copied, setCopied] = useState(false);
  if (!problem?.record.problem) return null;
  const rec = problem.record;
  const p = rec.problem!;
  const text = describeProblem(p.code, p.message);
  const details = p.details ?? [];
  const total = p.detailsTotal ?? details.length;
  const fault = p.guestFault && Object.keys(p.guestFault).length ? p.guestFault : null;
  const game = config.games.find((g) => g.id === problem.gameId);
  const files: [string, string | null | undefined][] = [
    ["Result file", p.resultPath],
    ["Log", p.logPath],
    ["Error log", p.errLogPath],
  ];

  const copy = async () => {
    const raw = detailsText(problem.gameName, p, { startedUtc: rec.startedUtc, diagnostic: rec.diagnostic });
    // The launcher removes the profile folder, user name and computer name before the text is copied.
    const safe = await api.redactText(raw).catch(() => raw);
    try {
      await navigator.clipboard.writeText(safe);
      setCopied(true);
      window.setTimeout(() => setCopied(false), 2500);
    } catch {
      /* the details stay readable in the dialog */
    }
  };

  return (
    <Dialog
      title={text.title}
      tone="bad"
      onClose={clearProblem}
      footer={
        <>
          {p.code === "executable-changed" && game && (
            <Button
              onClick={() => {
                clearProblem();
                beginInspect("verify", game.executablePath, game.id);
              }}
            >
              Verify again
            </Button>
          )}
          <Button variant="primary" onClick={clearProblem}>
            Close
          </Button>
        </>
      }
    >
      <p className="mb-1 text-[13px] text-fog-400">
        {problem.gameName}
        {rec.diagnostic && (
          <span className="ml-2" title="Unverified diagnostic parameters were supplied in the configuration file.">
            <Badge tone="warn">Diagnostic</Badge>
          </span>
        )}
      </p>
      <p className="mb-3 text-fog-100">{text.what}</p>
      {text.todo && <p className="mb-4 text-fog-300">{text.todo}</p>}
      <details className="rounded-xl bg-ink-800 px-4 py-2 text-[13px]">
        <summary className="cursor-pointer select-none py-1 font-medium text-fog-300">Details</summary>
        <div className="pb-2 pt-1">
          <KV k="Error code" v={p.code} mono />
          <KV k="Message" v={p.message || "none"} />
          {details.length > 0 && (
            <div className="py-1.5">
              <div className="text-fog-400">{details.length < total ? `Details (showing ${details.length} of ${total})` : `Details (${total})`}</div>
              <ul className="mt-1 max-h-48 overflow-auto font-mono text-[12px] text-fog-300">
                {details.map((d, i) => (
                  <li key={i} className="break-all py-0.5">
                    {d}
                  </li>
                ))}
              </ul>
            </div>
          )}
          {fault && (
            <div className="py-1.5">
              <div className="text-fog-400">What the application was doing when it stopped</div>
              {Object.entries(fault).map(([k, v]) => (
                <KV key={k} k={k} v={String(v)} mono />
              ))}
            </div>
          )}
          {rec.exitCode != null && <KV k="Runtime exit code" v={rec.exitCode} mono />}
          {files.map(([k, v]) => (v ? <KV key={k} k={k} v={v} mono /> : null))}
          <div className="mt-2 flex items-center gap-3">
            <Button size="sm" onClick={() => void copy()}>
              <Copy size={14} /> Copy details
            </Button>
            {copied && <span className="text-[12px] text-ok">Copied. Your user name and profile folder were removed.</span>}
          </div>
        </div>
      </details>
    </Dialog>
  );
}

const PURPOSE: Record<string, { title: string; confirm: string }> = {
  add: { title: "Add application", confirm: "Add" },
  change: { title: "Use a different file", confirm: "Use this file" },
  "first-play": { title: "Check before the first run", confirm: "Confirm and run" },
  verify: { title: "Verify the application again", confirm: "Confirm this file" },
};

/** The small confirmation that follows picking an executable: what it is, whether the runtime can load it, and the entitlement note. */
export function InspectDialog() {
  const { inspectFlow: f, confirmInspect, cancelInspect, config } = useStore();
  if (!f) return null;
  const i = f.inspection;
  const copy = PURPOSE[f.purpose];
  const game = f.gameId ? config.games.find((g) => g.id === f.gameId) : null;
  const same = !!(i?.sha256 && game?.executableSha256 && i.sha256 === game.executableSha256);
  const canConfirm = !!(i?.available && i.runnable && i.sha256);
  const fileName = i?.fileName ?? f.path.split(/[\\/]/).pop() ?? f.path;
  return (
    <Dialog
      title={copy.title}
      onClose={cancelInspect}
      footer={
        <>
          <Button onClick={cancelInspect}>Cancel</Button>
          {canConfirm && (
            <Button variant="primary" onClick={confirmInspect}>
              {copy.confirm}
            </Button>
          )}
        </>
      }
    >
      <div className="mb-3">
        <div className="break-all font-medium">{fileName}</div>
        <div className="break-all font-mono text-[12px] text-fog-400">{f.path}</div>
      </div>
      {!i && (
        <p className="mb-3 flex items-center gap-2 text-fog-300">
          <Loader2 size={16} className="spin" /> Checking the file...
        </p>
      )}
      {i && !i.available && <p className="mb-3 text-bad">{i.message ?? "The file could not be checked."}</p>}
      {i?.available && i.runnable && (
        <div className="mb-3">
          <p className="text-ok">Project Zero can load this file.</p>
          <p className="mt-1 text-[12px] text-fog-400">
            {i.sizeBytes != null ? `${fmtBytes(i.sizeBytes)}, ` : ""}SHA-256 {i.sha256?.slice(0, 16)}...
            {f.purpose === "verify" || f.purpose === "first-play" ? (same ? " (the same file as before)" : game?.executableSha256 ? " (different from the file you confirmed before)" : "") : ""}
          </p>
        </div>
      )}
      {i?.available && !i.runnable && (
        <div className="mb-3 space-y-2">
          <p className="text-bad">Project Zero cannot run this file.</p>
          {(i.problems ?? []).map((p, k) => {
            const t = describeProblem(p.code, p.message);
            return (
              <div key={k} className="rounded-xl bg-ink-800 px-3 py-2 text-[13px]">
                <div className="font-medium">{t.title}</div>
                <div className="text-fog-300">{t.what}</div>
                {t.todo && <div className="mt-1 text-fog-400">{t.todo}</div>}
                <div className="mt-1 break-all font-mono text-[11px] text-fog-500">
                  {p.code}: {p.message}
                </div>
              </div>
            );
          })}
        </div>
      )}
      {f.purpose === "verify" && canConfirm && !same && game?.executableSha256 && (
        <p className="mb-3 text-warn">Only confirm this if you updated or reinstalled the application yourself.</p>
      )}
      <p className="text-[13px] text-fog-400">Only add applications you are entitled to run. Project Zero does not run packaged or encrypted content.</p>
    </Dialog>
  );
}

/** The developer's compatibility gate result (shown from the developer tab of Diagnostics). */
export function GateDialog() {
  const { gateResult: r, clearGateResult } = useStore();
  if (!r) return null;
  const ok = r.outcome === "passed";
  const flagged = r.outcome === "diagnostic" || r.compatibility?.diagnostic === true;
  const gates = r.gates ?? [];
  const passed = gates.filter((g) => g.state === "Passed").length;
  const notReached = gates.filter((g) => g.state === "NotReached").length;
  const notApplied = r.notApplied ?? [];
  const otherStderr = (r.stderrLines ?? []).filter((l) => !/is not applied by this runtime$/.test(l));
  return (
    <Dialog wide title={`Compatibility test (developer): ${r.gameName}${flagged ? " - Diagnostic" : ""}`} tone={ok && !flagged ? "ok" : "bad"} onClose={clearGateResult} footer={<Button variant="primary" onClick={clearGateResult}>Close</Button>}>
      <p className="mb-3 text-fog-300">{r.message}</p>
      <div className="mb-3 rounded-xl bg-ink-800 px-4 py-2">
        <KV k="Exit code" v={r.exitCode ?? "none"} mono />
        <KV k="Duration" v={fmtDuration(r.durationSeconds)} />
        {r.reportPath && <KV k="Report" v={r.reportPath} mono />}
        <KV k="Log" v={r.logPath} mono />
        {r.errLogPath && <KV k="Error log" v={r.errLogPath} mono />}
      </div>
      {gates.length > 0 && (
        <div className="mb-3 rounded-xl bg-ink-800 px-4 py-3 text-[13px]">
          <div className="mb-1.5 flex flex-wrap items-center gap-2">
            <span className="font-medium">Gate result of this run</span>
            <span className="text-fog-400">
              {passed} passed, {gates.length - passed - notReached} failed, {notReached} not reached
            </span>
          </div>
          <div className="flex flex-wrap gap-1.5">
            {gates.map((g) => (
              <span key={g.id} title={`${g.id}: ${g.summary || g.state}`}>
                <Badge tone={g.state === "Passed" ? "ok" : g.state === "Failed" ? "bad" : "mute"}>{g.id}</Badge>
              </span>
            ))}
          </div>
          <p className="mt-2 text-[12px] text-fog-400">The gates say how far the runtime got with this program. They are not a compatibility rating.</p>
        </div>
      )}
      {notApplied.length > 0 && (
        <div className="mb-3 rounded-xl border border-warn/30 bg-warn/5 px-4 py-3 text-[13px]">
          <Badge tone="warn">Settings not applied</Badge>
          <p className="mt-1 font-mono text-[12px] text-warn">{notApplied.join(", ")}</p>
        </div>
      )}
      {otherStderr.length > 0 && (
        <div className="mb-3 rounded-xl border border-warn/30 bg-warn/5 px-4 py-3 text-[13px]">
          <Badge tone="warn">Runtime messages</Badge>
          {otherStderr.slice(0, 8).map((l, i) => (
            <p key={i} className="mt-1 break-all font-mono text-[12px] text-fog-300">{l}</p>
          ))}
        </div>
      )}
      {r.reportMissing && <p className="mb-3 text-warn">The runtime did not write a readable report for this run. The log may say why.</p>}
      {r.failedGates.map((g) => (
        <div key={g.id} className="mb-3 rounded-xl border border-bad/30 bg-bad/5 px-4 py-3">
          <div className="flex items-center gap-2">
            <Badge tone="bad">Gate {g.id} failed</Badge>
            <span className="font-medium">{g.summary}</span>
          </div>
          {g.diagnostics.map((d, i) => (
            <div key={i} className="mt-2 text-[13px]">
              <span className="font-mono text-bad">{d.code}</span> <span className="text-fog-300">{d.message}</span>
              {(d.module || d.symbol) && <div className="font-mono text-[12px] text-fog-400">{[d.module, d.symbol].filter(Boolean).join("!")}</div>}
            </div>
          ))}
        </div>
      ))}
      {r.guestFault && (
        <div className="rounded-xl border border-warn/30 bg-warn/5 px-4 py-3 text-[13px]">
          <Badge tone="warn">Guest fault</Badge> <span className="font-mono">{r.guestFault.code}</span> at <span className="font-mono">{r.guestFault.address}</span>
          <div className="mt-1 text-fog-300">{r.guestFault.description}</div>
        </div>
      )}
    </Dialog>
  );
}
