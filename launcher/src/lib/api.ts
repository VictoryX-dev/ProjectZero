import { invoke } from "@tauri-apps/api/core";
import { listen, type UnlistenFn } from "@tauri-apps/api/event";
import { open, save } from "@tauri-apps/plugin-dialog";
import type { PzConfig } from "../generated/config";
import type { PzCapabilityReport } from "../generated/capabilities";

export interface AppSnapshot {
  config: PzConfig;
  loadNotes: string[];
  loadProblem: string | null;
  appDir: string;
  configPath: string;
  running: string | null;
  launcherVersion: string;
  tauriVersion: string;
}

export interface CapState {
  ok: boolean;
  message: string;
  report: PzCapabilityReport | null;
  runtimePath: string | null;
  checkedUtc: string;
}

export interface GpuInfo {
  name: string;
  vendorId: string;
  deviceId: string;
  dedicatedVideoMemoryBytes: number;
  sharedSystemMemoryBytes: number;
  isSoftware: boolean;
  driverVersion: string | null;
  driverDate: string | null;
  driverProvider: string | null;
}

export interface Hardware {
  collectedUtc: string;
  cpu?: { name: string | null; logicalProcessors: number | null };
  memory?: { totalBytes: number; availableBytes: number } | null;
  os?: { name: string | null; displayVersion: string | null; build: string | null } | null;
  gpus: GpuInfo[];
  gpuError: string | null;
}

export interface FailedGate {
  id: string;
  summary: string;
  diagnostics: { code: string; message: string; module: string; symbol: string }[];
}

export interface RunFinished {
  gameId: string;
  gameName: string;
  outcome: string;
  message: string;
  exitCode: number | null;
  durationSeconds: number;
  reportPath: string | null;
  logPath: string;
  /** The runtime's stderr of this run, kept apart from its report text. */
  errLogPath?: string;
  /** Lines the runtime wrote on stderr (at most 20). */
  stderrLines?: string[];
  /** Setting keys the runtime said it did not apply (parsed from stderr). */
  notApplied?: string[];
  /** The gates of the runtime's report, in order. */
  gates?: { id: string; state: string; summary: string }[];
  compatibility: Record<string, unknown> | null;
  failedGates: FailedGate[];
  guestFault: { code: string; address: string; description: string; attributed_to: string } | null;
  reportMissing: boolean;
}

export interface FileEntry {
  name: string;
  bytes: number;
  modifiedUtc: string;
}

const errText = (e: unknown) => (typeof e === "string" ? e : e instanceof Error ? e.message : JSON.stringify(e));

async function call<T>(cmd: string, args?: Record<string, unknown>): Promise<T> {
  try {
    return await invoke<T>(cmd, args);
  } catch (e) {
    throw new Error(errText(e));
  }
}

export const api = {
  getState: () => call<AppSnapshot>("get_state"),
  saveConfig: (config: PzConfig) => call<AppSnapshot>("save_config", { config }),
  resetConfig: (scope: "settings" | "all") => call<AppSnapshot>("reset_config", { scope }),
  importConfig: (path: string) => call<AppSnapshot>("import_config", { path }),
  exportConfig: (path: string) => call<void>("export_config", { path }),
  getCapabilities: (refresh = false) => call<CapState>("get_capabilities", { refresh }),
  getHardware: (refresh = false) => call<Hardware>("get_hardware", { refresh }),
  launchGame: (gameId: string) => call<unknown>("launch_game", { gameId }),
  listRuntimeFiles: () => call<{ reports: FileEntry[]; logs: FileEntry[] }>("list_runtime_files"),
  readRuntimeFile: (kind: "report" | "log", name: string) => call<string>("read_runtime_file", { kind, name }),
  exportDiagnostics: (path: string) => call<{ path: string; entries: string[] }>("export_diagnostics", { path }),
  checkFiles: (paths: string[]) => call<boolean[]>("check_files", { paths }),
  readImage: (path: string) => call<string>("read_image", { path }),
  effectiveSettings: (gameId: string | null) => call<Record<string, Record<string, unknown>>>("get_effective_settings", { gameId }),
  logUiError: (message: string) => call<void>("log_ui_error", { message }).catch(() => undefined),
  onRunStarted: (cb: (p: { gameId: string }) => void): Promise<UnlistenFn> => listen<{ gameId: string }>("run-started", (e) => cb(e.payload)),
  onRunFinished: (cb: (p: RunFinished) => void): Promise<UnlistenFn> => listen<RunFinished>("run-finished", (e) => cb(e.payload)),
};

export async function pickFile(title: string, filters?: { name: string; extensions: string[] }[]): Promise<string | null> {
  const r = await open({ title, multiple: false, directory: false, filters });
  return typeof r === "string" ? r : null;
}

export async function pickSavePath(title: string, defaultPath: string, filters?: { name: string; extensions: string[] }[]): Promise<string | null> {
  return (await save({ title, defaultPath, filters })) ?? null;
}
