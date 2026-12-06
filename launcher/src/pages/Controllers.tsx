import { useControllers, gamepadApiAvailable } from "../lib/gamepad";
import { Badge, Card } from "../components/ui";

const GUIDE: [string, string][] = [
  ["D-pad or left stick", "Move between controls"],
  ["A / Cross", "Activate the focused control (a list steps to its next option)"],
  ["B / Circle", "Close a dialog; from a page, go out to the sidebar, then back to the previous page"],
  ["LB / L1 and RB / R1", "Previous and next section in the sidebar"],
  ["Left / right on a list or slider", "Change its value"],
];

/** Controllers the WebView reports, and how the launcher itself is driven with them. */
export function ControllersPanel() {
  const pads = useControllers();
  return (
    <Card className="mb-5">
      <h3 className="font-display text-base font-semibold">Connected controllers</h3>
      <p className="mt-1 max-w-2xl text-[13px] text-fog-400">
        Xbox controllers (through XInput), DualSense, DualSense Edge and DualShock 4 can drive this launcher. The type is read from the identifier the system reports for the device.
      </p>
      {!gamepadApiAvailable() ? (
        <p className="mt-3 rounded-xl bg-warn/10 px-4 py-3 text-[13px] text-warn">This window does not provide the system gamepad interface, so controllers cannot be detected.</p>
      ) : pads.length === 0 ? (
        <p className="mt-3 rounded-xl bg-ink-800 px-4 py-3 text-[13px] text-fog-300">No controller detected. Connect one and press any button on it: the system only lists a controller after its first input, and only while this window is in front.</p>
      ) : (
        <ul className="mt-3 space-y-2">
          {pads.map((p) => (
            <li key={`${p.index}-${p.id}`} className="rounded-xl bg-ink-800 px-4 py-3">
              <div className="flex flex-wrap items-center gap-2">
                <span className="font-medium">{p.name}</span>
                <Badge tone={p.kind.kind === "other" ? "warn" : "accent"}>{p.kind.label}</Badge>
                <Badge tone={p.standard ? "ok" : "warn"}>{p.standard ? "Launcher navigation on" : "Not used for navigation"}</Badge>
              </div>
              <div className="mt-1 text-[12px] text-fog-400">
                Slot {p.index}, {p.standard ? "standard layout" : "non-standard layout (the system could not map this device to the standard button layout)"}, {p.buttons} buttons, {p.axes} axes
                {p.kind.vendor ? `, USB ${p.kind.vendor}:${p.kind.product}` : ""}
              </div>
              <div className="selectable mt-1 break-all font-mono text-[11px] text-fog-500">{p.id}</div>
            </li>
          ))}
        </ul>
      )}
      <h4 className="mb-1 mt-5 font-display text-sm font-semibold">Navigating the launcher</h4>
      <dl className="grid grid-cols-[220px_1fr] gap-x-4 gap-y-1 text-[13px]">
        {GUIDE.map(([k, v]) => (
          <div key={k} className="contents">
            <dt className="text-fog-100">{k}</dt>
            <dd className="text-fog-400">{v}</dd>
          </div>
        ))}
      </dl>
      <p className="mt-4 text-[13px] text-fog-400">Controller mapping, vibration, adaptive triggers, haptics and gyro inside a game are features of the runtime. Their settings below stay disabled, with the reason, until the runtime reports them as supported.</p>
    </Card>
  );
}
