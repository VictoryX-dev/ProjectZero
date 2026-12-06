import type { LastPlayed } from "../generated/config";
import type { RunProblem } from "./api";

/**
 * What a person is told about an error code of the runtime (or of the launcher itself): a short title,
 * what happened in plain words, and what can be done about it. The technical message, the code and the
 * listed details stay in the dialog's collapsed "Details" section. The runtime's error codes are a closed
 * set; an unknown code falls back to a generic text that shows the runtime's own message.
 */
export interface ProblemText {
  title: string;
  what: string;
  todo?: string;
}

const TEXTS: Record<string, ProblemText> = {
  "executable-unreadable": {
    title: "The file could not be read",
    what: "Project Zero could not open the application's file. It may have been moved or deleted, or another program may be using it.",
    todo: "Check that the file is still there and that you can open it, then try again.",
  },
  "executable-too-large": {
    title: "The file is too large",
    what: "This executable is larger than Project Zero can load, so it cannot be run.",
  },
  "executable-changed": {
    title: "The application file has changed",
    what: "The file is no longer the one you confirmed when you added it. It may have been updated or replaced. Project Zero only runs the exact file you confirmed.",
    todo: "If you updated or reinstalled the application yourself, choose Verify again. If you did not, do not run it: the file may have been modified.",
  },
  "packaged-container": {
    title: "This is a package, not an application",
    what: "The file is a package or an archive. Project Zero does not run packaged or encrypted content.",
    todo: "Choose the application's own executable (.exe) instead.",
  },
  "unsupported-executable": {
    title: "This kind of program cannot be run",
    what: "Project Zero can only run 64-bit Windows applications, and this file is not one it can load.",
  },
  "missing-functions": {
    title: "The application needs features Project Zero does not have yet",
    what: "The application uses system functions that this version of Project Zero cannot provide, so it cannot start. This is a limit of Project Zero, not a problem with your computer.",
    todo: "Nothing to change on your side. The details list the missing functions; a newer version of Project Zero may add them.",
  },
  "runtime-initialization-failed": {
    title: "Project Zero could not get ready",
    what: "The runtime could not set itself up. The most common reason is that no usable graphics device was found.",
    todo: "Update your graphics driver and make sure a DirectX 12 graphics card is available. Without one, Advanced settings has an option to allow a (very slow) software renderer.",
  },
  "application-fault": {
    title: "The application stopped unexpectedly",
    what: "The application ended because of an unhandled error while it was running. That can come from the application itself or from something Project Zero does not fully support yet.",
    todo: "You can try again. If it keeps happening, copy the details when you report it.",
  },
  "threads-not-stopped": {
    title: "The application did not shut down cleanly",
    what: "The application ended, but some of its background work could not be stopped.",
    todo: "Close anything of the application that is still open before you run it again.",
  },
  "internal-error": {
    title: "Project Zero ran into an internal error",
    what: "Something went wrong inside the runtime.",
    todo: "Try again. If it happens again, copy the details when you report it.",
  },
  // Raised by the launcher itself.
  "result-missing": {
    title: "The run ended without saying why",
    what: "The runtime stopped without leaving a report of what happened.",
    todo: "Try again. The details hold everything the launcher knows about this run.",
  },
  "runtime-not-started": {
    title: "Project Zero could not be started",
    what: "The launcher could not start the runtime program.",
    todo: "Check that the runtime file is still there and is not blocked by security software.",
  },
  "runtime-not-found": {
    title: "The runtime was not found",
    what: "The launcher could not find the Project Zero runtime.",
    todo: "Put pz_app_gate_runner.exe next to the launcher (or in a folder named runtime next to it), or install Project Zero again.",
  },
  "runtime-unsupported": {
    title: "This runtime cannot run applications from the launcher",
    what: "This version of the runtime does not support running applications from the launcher.",
    todo: "Install a newer version of the runtime.",
  },
};

export function describeProblem(code: string, message: string): ProblemText {
  const known = TEXTS[code];
  if (known) return known;
  return {
    title: "Something went wrong",
    what: message ? `The runtime reported an error the launcher does not know: ${message}` : "The runtime reported an error the launcher does not know.",
    todo: "Try again. If it happens again, copy the details when you report it.",
  };
}

export function isKnownProblem(code: string): boolean {
  return code in TEXTS;
}

/** The plain text "Copy details" puts on the clipboard (the launcher redacts the user's profile before it is copied). */
export function detailsText(gameName: string, p: RunProblem, extra: { startedUtc?: string; diagnostic?: boolean }): string {
  const lines = [`Project Zero: ${gameName}`, `Error code: ${p.code}`, `Message: ${p.message}`];
  if (extra.startedUtc) lines.push(`Started: ${extra.startedUtc}`);
  if (extra.diagnostic) lines.push("Diagnostic run: unverified diagnostic parameters were supplied in the configuration file.");
  const details = p.details ?? [];
  if (details.length) {
    const total = p.detailsTotal ?? details.length;
    lines.push(`Details (${details.length === total ? total : `${details.length} of ${total}`}):`, ...details.map((d) => `  ${d}`));
  }
  const fault = p.guestFault;
  if (fault && Object.keys(fault).length) lines.push("Application fault:", ...Object.entries(fault).map(([k, v]) => `  ${k}: ${String(v)}`));
  const files: [string, string | null | undefined][] = [
    ["Result file", p.resultPath],
    ["Log", p.logPath],
    ["Error log", p.errLogPath],
  ];
  for (const [k, v] of files) if (v) lines.push(`${k}: ${v}`);
  return lines.join("\n");
}

export interface LastRunView {
  label: string;
  tone: "ok" | "bad" | "warn" | "mute";
  /** There is an error dialog to open for this run. */
  hasProblem: boolean;
  diagnostic: boolean;
}

/** The plain last-run wording: ended normally, stopped with an error, or did not start. */
export function lastRunView(lp: LastPlayed | null | undefined): LastRunView | null {
  if (!lp) return null;
  const hasProblem = !!lp.problem;
  const diagnostic = lp.diagnostic === true;
  switch (lp.outcome) {
    case "exited":
      return { label: "Ended normally", tone: hasProblem ? "bad" : "ok", hasProblem, diagnostic };
    case "not-started":
      return { label: "Did not start", tone: "bad", hasProblem, diagnostic };
    case "faulted":
    case "stranded":
    case "unknown-exit":
      return { label: "Stopped with an error", tone: "bad", hasProblem, diagnostic };
    default:
      // A record that predates running applications from the launcher: nothing to say about it.
      return null;
  }
}
