import { useEffect, useRef, type ButtonHTMLAttributes, type ReactNode } from "react";
import { X } from "lucide-react";

export function cx(...a: (string | false | null | undefined)[]) {
  return a.filter(Boolean).join(" ");
}

type BtnProps = ButtonHTMLAttributes<HTMLButtonElement> & { variant?: "primary" | "ghost" | "danger" | "quiet"; size?: "md" | "lg" | "sm" };
export function Button({ variant = "ghost", size = "md", className, ...p }: BtnProps) {
  const v = {
    primary: "bg-accent text-white hover:bg-accent-600 shadow-[0_8px_28px_-10px_rgba(139,92,246,0.9)] disabled:bg-ink-600 disabled:text-fog-500 disabled:shadow-none",
    ghost: "bg-ink-700 text-fog-100 hover:bg-ink-600 disabled:text-fog-500 disabled:hover:bg-ink-700",
    quiet: "bg-transparent text-fog-300 hover:bg-ink-700 disabled:text-fog-500",
    danger: "bg-bad/15 text-bad hover:bg-bad/25 disabled:opacity-50",
  }[variant];
  const s = { sm: "h-8 px-3 text-[13px]", md: "h-9 px-4", lg: "h-14 px-10 text-lg font-semibold tracking-wide" }[size];
  return (
    <button
      {...p}
      className={cx("inline-flex items-center justify-center gap-2 rounded-xl font-medium transition-colors duration-150 disabled:cursor-not-allowed focus-visible:outline-2 focus-visible:outline-offset-2 focus-visible:outline-accent-400", v, s, className)}
    />
  );
}

export function Card({ children, className }: { children: ReactNode; className?: string }) {
  return <section className={cx("rounded-2xl border border-ink-700/70 bg-ink-850 p-5", className)}>{children}</section>;
}

export function PageHeader({ title, subtitle, right }: { title: string; subtitle?: ReactNode; right?: ReactNode }) {
  return (
    <header className="mb-6 flex items-end justify-between gap-6">
      <div>
        <h1 className="font-display text-[26px] font-semibold tracking-tight">{title}</h1>
        {subtitle && <p className="mt-1 max-w-2xl text-fog-400">{subtitle}</p>}
      </div>
      {right}
    </header>
  );
}

export function Badge({ children, tone = "mute" }: { children: ReactNode; tone?: "mute" | "ok" | "warn" | "bad" | "accent" }) {
  const t = { mute: "bg-ink-700 text-fog-300", ok: "bg-ok/15 text-ok", warn: "bg-warn/15 text-warn", bad: "bg-bad/15 text-bad", accent: "bg-accent/20 text-accent-400" }[tone];
  return <span className={cx("inline-flex items-center rounded-md px-2 py-0.5 text-[11px] font-medium uppercase tracking-wide", t)}>{children}</span>;
}

export function Toggle({ checked, onChange, disabled }: { checked: boolean; onChange: (v: boolean) => void; disabled?: boolean }) {
  return (
    <button
      role="switch"
      aria-checked={checked}
      disabled={disabled}
      onClick={() => onChange(!checked)}
      className={cx(
        "relative h-6 w-11 shrink-0 rounded-full transition-colors duration-150 disabled:cursor-not-allowed focus-visible:outline-2 focus-visible:outline-offset-2 focus-visible:outline-accent-400",
        checked ? (disabled ? "bg-ink-500" : "bg-accent") : "bg-ink-600",
      )}
    >
      <span className={cx("absolute top-0.5 h-5 w-5 rounded-full bg-fog-100 transition-all duration-150", checked ? "left-[22px]" : "left-0.5", disabled && "bg-fog-400")} />
    </button>
  );
}

export function Slider({ value, min, max, step, onChange, disabled, unit }: { value: number; min: number; max: number; step: number; onChange: (v: number) => void; disabled?: boolean; unit?: string }) {
  const fill = max > min ? ((value - min) / (max - min)) * 100 : 0;
  return (
    <div className="flex w-64 items-center gap-3">
      <input
        type="range"
        min={min}
        max={max}
        step={step}
        value={value}
        disabled={disabled}
        style={{ ["--fill" as string]: `${fill}%` }}
        onChange={(e) => onChange(Number(e.target.value))}
        className="w-full"
      />
      <span className="w-16 text-right font-mono text-[13px] text-fog-300">
        {value}
        {unit ? ` ${unit}` : ""}
      </span>
    </div>
  );
}

const field = "h-9 rounded-xl border border-ink-600 bg-ink-800 px-3 text-fog-100 outline-none transition-colors focus:border-accent disabled:cursor-not-allowed disabled:text-fog-500";

export function Select({ value, options, onChange, disabled, width = "w-72" }: { value: string; options: { value: string; label: string }[]; onChange: (v: string) => void; disabled?: boolean; width?: string }) {
  const known = options.some((o) => o.value === value);
  return (
    <select value={value} disabled={disabled} onChange={(e) => onChange(e.target.value)} className={cx(field, width)}>
      {!known && <option value={value}>{value || "(none)"}</option>}
      {options.map((o) => (
        <option key={o.value} value={o.value}>
          {o.label}
        </option>
      ))}
    </select>
  );
}

export function TextInput({ value, onChange, disabled, placeholder, className, mono }: { value: string; onChange: (v: string) => void; disabled?: boolean; placeholder?: string; className?: string; mono?: boolean }) {
  return <input value={value} disabled={disabled} placeholder={placeholder} onChange={(e) => onChange(e.target.value)} className={cx(field, "w-64", mono && "font-mono text-[13px]", className)} />;
}

export function NumberInput({ value, min, max, onChange, disabled, unit }: { value: number; min?: number; max?: number; onChange: (v: number) => void; disabled?: boolean; unit?: string }) {
  return (
    <div className="flex items-center gap-2">
      <input
        type="number"
        value={value}
        min={min}
        max={max}
        disabled={disabled}
        onChange={(e) => {
          const n = Number(e.target.value);
          if (Number.isFinite(n)) onChange(Math.min(max ?? Infinity, Math.max(min ?? -Infinity, Math.round(n))));
        }}
        className={cx(field, "w-32 font-mono text-[13px]")}
      />
      {unit && <span className="text-fog-400">{unit}</span>}
    </div>
  );
}

export function Dialog({ title, children, onClose, footer, tone = "default", wide }: { title: string; children: ReactNode; onClose: () => void; footer?: ReactNode; tone?: "default" | "bad" | "ok"; wide?: boolean }) {
  const ref = useRef<HTMLDivElement>(null);
  useEffect(() => {
    ref.current?.focus();
    const h = (e: KeyboardEvent) => e.key === "Escape" && onClose();
    window.addEventListener("keydown", h);
    return () => window.removeEventListener("keydown", h);
  }, [onClose]);
  return (
    <div className="fixed inset-0 z-50 flex items-center justify-center bg-ink-950/75 p-6 backdrop-blur-sm" onMouseDown={(e) => e.target === e.currentTarget && onClose()}>
      <div ref={ref} tabIndex={-1} role="dialog" aria-modal="true" aria-label={title} className={cx("page-in flex max-h-[85vh] w-full flex-col overflow-hidden rounded-2xl border bg-ink-850 shadow-2xl outline-none", wide ? "max-w-3xl" : "max-w-xl", tone === "bad" ? "border-bad/40" : tone === "ok" ? "border-ok/40" : "border-ink-600")}>
        <div className="flex items-center justify-between border-b border-ink-700 px-5 py-4">
          <h2 className={cx("font-display text-lg font-semibold", tone === "bad" && "text-bad")}>{title}</h2>
          <button onClick={onClose} aria-label="Close" className="rounded-lg p-1 text-fog-400 hover:bg-ink-700 hover:text-fog-100">
            <X size={18} />
          </button>
        </div>
        <div className="selectable overflow-auto px-5 py-4">{children}</div>
        {footer && <div className="flex justify-end gap-2 border-t border-ink-700 px-5 py-3">{footer}</div>}
      </div>
    </div>
  );
}

export function Row({ label, hint, children, disabledReason, badges }: { label: string; hint?: string; children: ReactNode; disabledReason?: string; badges?: ReactNode }) {
  return (
    <div className="flex items-center justify-between gap-6 border-b border-ink-700/60 py-3.5 last:border-0">
      <div className={cx("min-w-0 flex-1", disabledReason && "opacity-60")}>
        <div className="flex items-center gap-2">
          <span className="font-medium">{label}</span>
          {badges}
        </div>
        {hint && <p className="mt-0.5 text-[13px] text-fog-400">{hint}</p>}
        {disabledReason && <p className="mt-1 text-[12px] text-warn/90">{disabledReason}</p>}
      </div>
      <div className={cx("shrink-0", disabledReason && "opacity-70")}>{children}</div>
    </div>
  );
}

export function KV({ k, v, mono }: { k: string; v: ReactNode; mono?: boolean }) {
  return (
    <div className="flex justify-between gap-4 py-1.5 text-[13px]">
      <span className="shrink-0 text-fog-400">{k}</span>
      <span className={cx("selectable min-w-0 text-right text-fog-100 [overflow-wrap:anywhere]", mono && "break-all font-mono")}>{v}</span>
    </div>
  );
}
