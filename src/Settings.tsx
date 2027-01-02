import { Fragment, useEffect, useId, useMemo, useState } from "react";
import { getVersion } from "@tauri-apps/api/app";
import { invoke } from "@tauri-apps/api/core";
import { listen } from "@tauri-apps/api/event";
import { currentMonitor, getCurrentWindow } from "@tauri-apps/api/window";
import { parseIcs } from "./ics";
import { ACCENTS, accentOf, COST, EMPTY_SETTINGS, FEATURES, GROUPS, MATERIALS, MAX_SHORTCUTS, LOOKS, MOVES, PRESETS, prefsOf, TASKBAR_DEFAULTS, SHORTCUTS, STYLES, surfaceVars, TAB_LABEL, type Prefs, type Settings as Saved, type TaskbarStyle } from "./prefs";
import { ICONS, Icon } from "./icons";
import { Pet } from "./extras";
import "./settings.css";

// In Pulo the window has Windows' acrylic behind it (lib.rs open_window), so the page leaves its
// background clear; in a plain browser it keeps its own.
if ("__TAURI_INTERNALS__" in window) {
  document.documentElement.classList.add("backdrop");
  void wallpaperBackdrop();
}

// Windows can turn its acrylic off for every app, which leaves the window flat grey. So the page
// draws its own, as Windows' Mica does: its screen's wallpaper, blurred once, lined up with the
// window. Only the wallpaper shows through, not the windows behind; that keeps it free per frame.
async function wallpaperBackdrop() {
  const win = getCurrentWindow();
  const root = document.documentElement;
  const blurred = new Map<string, Promise<string>>(); // by screen; "" when it has no picture
  const blur = async (x: number, y: number, w: number, h: number) => {
    try {
      const img = await createImageBitmap(new Blob([await invoke<ArrayBuffer>("wallpaper", { x, y })]));
      // An eighth of the screen, blurred: the browser's upscaling smooths it further.
      const c = document.createElement("canvas");
      c.width = Math.round(w / 8);
      c.height = Math.round(h / 8);
      const g = c.getContext("2d")!;
      g.filter = "blur(6px) saturate(1.4)";
      const pad = 12; // drawn past the edges, so the blur doesn't darken them
      const k = Math.max((c.width + 2 * pad) / img.width, (c.height + 2 * pad) / img.height); // shortcut: Fill only; Fit, Tile and Span place it differently, add them if someone uses them
      g.drawImage(img, (c.width - img.width * k) / 2, (c.height - img.height * k) / 2, img.width * k, img.height * k);
      return c.toDataURL("image/jpeg", 0.9);
    } catch {
      return ""; // a solid-colour desktop, or a picture the page can't read: Windows' acrylic stays
    }
  };
  const place = async () => {
    const [m, at] = await Promise.all([currentMonitor(), win.innerPosition()]);
    if (!m) return;
    const key = `${m.position.x},${m.position.y},${m.size.width}x${m.size.height}`;
    if (!blurred.has(key)) blurred.set(key, blur(m.position.x, m.position.y, m.size.width, m.size.height));
    const url = await blurred.get(key)!;
    const s = m.scaleFactor;
    root.classList.toggle("wall", !!url);
    root.style.setProperty("--wall", url && `url(${url})`);
    root.style.setProperty("--wall-size", `${m.size.width / s}px ${m.size.height / s}px`);
    root.style.setProperty("--wall-at", `${(m.position.x - at.x) / s}px ${(m.position.y - at.y) / s}px`);
  };
  await place();
  await win.onMoved(() => void place());
  await win.onScaleChanged(() => void place());
}

// The pages in the sidebar. The words after the title are what the search box also matches.
const PAGES = [
  ["look", "Appearance", ICONS.palette, "look style pill notch bubble space gap top open hover click animation motion move screen monitor slide fade pop material glass frosted translucent see-through transparency opacity frost blur haze black rest time clock dot pet accent color colour white green preview"],
  ["behavior", "Behavior", ICONS.gear, "start windows startup login hide mouse near tuck idle away fullscreen full-screen video youtube browser chrome edge firefox maximized apps click through ctrl screenshots recording sharing"],
  ["taskbar", "Taskbar", ICONS.taskbar, "taskbar dock mac macos glass dark light acrylic tint contrast opacity frost blur hover glide tile magnify magnification grow icons pills tray clock winglass windows position top bottom side right vertical move hidden alignment left center search auto hide combine badges flashing task view desktop corner displays monitors"],
  ["features", "Features", ICONS.apps, [...FEATURES, ...PRESETS].map((f) => `${f[1]} ${f[2]}`).join(" ") + ` ${Object.values(GROUPS).join(" ")} lyrics lrclib sets presets all`],
  ["tabs", "Tab order", ICONS.tabs, "tabs order now recent focus agents to do todo tools"],
  ["shortcuts", "Shortcuts", ICONS.calculator, "shortcuts buttons beside left right " + Object.values(SHORTCUTS).join(" ")],
  ["focus", "Focus timer", ICONS.timer, "pomodoro focus break long rounds minutes automatically stopwatch timer"],
  ["calendar", "Calendar", ICONS.calendar, "calendar ics ical google outlook events link"],
  ["about", "About", ICONS.info, "version github source problem bug update updates check install auto automatic automatically"],
] as const;
type Page = (typeof PAGES)[number][0];
const load = (): Page => {
  try {
    const p = localStorage.getItem("settings-page");
    return PAGES.some((x) => x[0] === p) ? (p as Page) : "look";
  } catch {
    return "look";
  }
};

/** Minutes fields: whole numbers in a sane range, or the field is left as it was. */
const minutes = (v: string, max: number) => {
  const n = Math.round(Number(v));
  return Number.isFinite(n) && n >= 1 && n <= max ? n : null;
};

/** A row of a settings card: what it is on the left, its control on the right. */
function Row({ label, help, children }: { label: string; help?: React.ReactNode; children: React.ReactNode }) {
  return (
    <div className="item">
      <span className="item-text">
        <span className="item-label">{label}</span>
        {help && <span className="item-help">{help}</span>}
      </span>
      {children}
    </div>
  );
}

/** Two to four choices side by side, one of them on. */
function Choice<T extends string | number>(p: { label: string; value: T; options: readonly (readonly [T, string])[]; onChange: (v: T) => void }) {
  const name = useId();
  return (
    <div className="seg" role="radiogroup" aria-label={p.label}>
      {p.options.map(([v, text]) => (
        <label key={String(v)} className={p.value === v ? "on" : ""}>
          <input type="radio" name={name} className="sr" checked={p.value === v} onChange={() => p.onChange(v)} />
          {text}
        </label>
      ))}
    </div>
  );
}

/** A row that is one on/off switch; the whole row toggles it. */
function Switch(p: { label: string; help?: React.ReactNode; checked: boolean; onChange: (on: boolean) => void; disabled?: boolean; sub?: boolean }) {
  const id = useId();
  return (
    <label className={`item${p.sub ? " sub" : ""}${p.disabled ? " disabled" : ""}`}>
      <span className="item-text">
        <span className="item-label">{p.label}</span>
        {p.help && (
          <span className="item-help" id={id}>
            {p.help}
          </span>
        )}
      </span>
      <input
        type="checkbox"
        role="switch"
        className="switch"
        checked={p.checked}
        disabled={p.disabled}
        aria-describedby={p.help ? id : undefined}
        onChange={(e) => p.onChange(e.target.checked)}
      />
    </label>
  );
}

/** How many of a list are on, as a thin bar. The count beside it is the text version. */
const Bar = ({ n, of }: { n: number; of: number }) => (
  <span className="bar" aria-hidden="true">
    <span style={{ width: `${(100 * n) / of}%` }} />
  </span>
);

const Chevron = ({ up }: { up?: boolean }) => (
  <svg width="14" height="14" viewBox="0 0 16 16" aria-hidden="true">
    <path d={up ? "M4 10l4-4 4 4" : "M4 6l4 4 4-4"} fill="none" stroke="currentColor" strokeWidth="1.6" strokeLinecap="round" strokeLinejoin="round" />
  </svg>
);

/** The island at rest, drawn as the choices below set it, over half a picture and half a white
 *  window. Play runs the move to another screen. */
function Preview({ style, prefs, pet }: { style: string; prefs: Prefs; pet: boolean }) {
  const [run, setRun] = useState(0);
  const time = new Date().toLocaleTimeString([], { hour: "numeric", minute: "2-digit" });
  const bubble = style === "bubble";
  return (
    <div className="preview" style={{ "--accent": accentOf(prefs.accent), ...surfaceVars(prefs) } as React.CSSProperties}>
      <div key={run} className={`pv-pill ${style} m-${prefs.material}${run ? ` pv-${prefs.move}` : ""}`} aria-label="Preview of the island" role="img">
        {!bubble && <span className="pv-slot">{pet && <Pet mood="idle" />}</span>}
        {!bubble && <span className="pv-time">{prefs.showTime ? time : ""}</span>}
        <span className="pv-slot">{prefs.showDot && <span className="pv-dot" />}</span>
      </div>
      <button className="pv-play" onClick={() => setRun((n) => n + 1)}>
        <Icon d={ICONS.play} size={12} /> Play the move
      </button>
    </div>
  );
}

const APP_COLORS = ["#2f7bf6", "#f5a524", "#22b07d", "#8b5cf6", "#e5484d", "#12a4b8", "#eab308"];

/** The dock as the choices below set it, at its real size, along the bottom of half a picture and
 *  half a white window. The third icon shows what hovering does. Figures as in tap/tap.cpp. */
// Light glass has dark text, which a thinner tint over a dark desktop would hide (skin.rs apply).
const HIDE_HELP = [
  "It stays on screen, and windows end at its edge",
  "It stays until a window covers it, then slides in when the mouse reaches its edge of the screen",
  "It slides in when the mouse reaches its edge of the screen",
];
const minTint = (dark: boolean, blur: boolean) => (dark ? (blur ? 0 : 30) : 55);

function DockPreview({ bar, size }: { bar: TaskbarStyle; size: number }) {
  const s = size / 100;
  const tile = Math.min(24 * s + 10, 38); // the dock's own sums, as in tap.cpp
  const ph = tile + 8;
  const a = Math.max(bar.tint, minTint(bar.dark, bar.blur)) / 100;
  const grow = (i: number) => {
    const d = Math.abs(i - 2);
    return bar.glide || d >= 2.5 ? 1 : Math.min(1 + ((bar.magnify / 100) * (Math.cos((Math.PI * d) / 2.5) + 1)) / 2, 1.8 / s);
  };
  const vars = {
    "--glass": bar.dark ? `rgba(30, 30, 34, ${a})` : `rgba(236, 236, 240, ${a})`,
    "--rim": bar.dark ? "rgba(255, 255, 255, 0.59), rgba(255, 255, 255, 0.16), rgba(255, 255, 255, 0.43)" : "#fff, rgba(255, 255, 255, 0.43), rgba(255, 255, 255, 0.82)",
    "--dim": bar.dark ? 0.55 : 1, // the dock only darkens what is bright; this preview, all of it
    "--mark": bar.dark ? "color-mix(in srgb, AccentColor 55%, white)" : "AccentColor", // Windows lightens its accent on dark
    "--ink": bar.dark ? "#fff" : "rgba(0, 0, 0, 0.9)",
    "--ph": `${ph}px`,
    "--icon": `${24 * s}px`,
    "--btn": `${tile + 10}px`,
    "--tile": `${tile}px`,
  } as React.CSSProperties;
  return (
    <div className="dock-preview" style={vars} role="img" aria-label="Preview of the dock">
      <div className={`dp-pill${bar.blur ? " blur" : ""}`}>
        {APP_COLORS.map((c, i) => (
          <span key={c} className="dp-btn">
            {(i === 1 || (bar.glide && i === 2)) && <span className={`dp-tile${i === 1 ? " front" : ""}`} />}
            <span
              className="dp-icon"
              style={{
                background: c,
                transformOrigin: bar.glide ? "50% 50%" : "50% 100%",
                transform: bar.glide && i === 2 ? "rotate(7deg)" : `scale(${grow(i)})`,
              }}
            />
            {i < 4 && <span className={`dp-dot${i === 1 ? " front" : i === 3 ? " two" : ""}`} />}
          </span>
        ))}
      </div>
      <div className={`dp-pill dp-tray${bar.blur ? " blur" : ""}`}>9:41 AM</div>
    </div>
  );
}

export default function Settings() {
  const [saved, setSaved] = useState<Saved>(EMPTY_SETTINGS);
  const prefs = useMemo(() => prefsOf(saved), [saved]);
  const [url, setUrl] = useState("");
  const [status, setStatus] = useState<{ text: string; error?: boolean } | null>(null);
  const [busy, setBusy] = useState(false);
  const [autostart, setAutostart] = useState(false);
  const [hotkeyOk, setHotkeyOk] = useState(true);

  useEffect(() => {
    invoke<boolean>("hotkey_ok").then(setHotkeyOk);
    invoke<Saved>("get_settings").then((s) => {
      setSaved(s);
      setUrl(s.calendar_url);
    });
    invoke<boolean>("autostart_enabled").then(setAutostart);
    const un = listen<Saved>("settings", (e) => setSaved(e.payload));
    return () => void un.then((f) => f());
  }, []);

  const savePrefs = (patch: Partial<Prefs>) => {
    const ui = { ...prefs, ...patch };
    setSaved((s) => ({ ...s, ui }));
    invoke("set_prefs", { ui });
  };
  // The switches before the last bulk change (a set, all on, all off), for its Undo.
  const [undo, setUndo] = useState<string[] | null>(null);
  const saveOff = (off: string[]) => {
    setSaved((s) => ({ ...s, off }));
    invoke("set_prefs", { off });
  };
  const setFeature = (f: string, on: boolean) => {
    setUndo(null);
    saveOff(on ? saved.off.filter((x) => x !== f) : [...saved.off, f]);
  };
  const setAll = (off: string[]) => {
    setUndo(saved.off);
    saveOff(off);
  };
  const setShortcut = (side: "left" | "right", slot: number, target: string) => {
    const list = [...prefs[side]];
    list[slot] = target;
    savePrefs({ [side]: list.filter(Boolean) });
  };

  const saveCalendar = async (e: React.FormEvent) => {
    e.preventDefault();
    setBusy(true);
    setStatus({ text: "Loading calendar…" });
    try {
      const text = await invoke<string>("set_calendar", { url });
      setStatus({
        text: url.trim() ? `Connected. ${parseIcs(text).length} events found.` : "Calendar removed.",
      });
    } catch (err) {
      setStatus({ text: String(err), error: true });
    }
    setBusy(false);
  };

  const pomo = prefs.pomodoro;
  const pomoField = (key: "focus" | "short" | "long" | "every", label: string, unit: string, max: number) => (
    <label className="item">
      <span className="item-label">{label}</span>
      <span className="unit">
        <input
          type="number"
          min={1}
          max={max}
          defaultValue={pomo[key]}
          key={pomo[key]} // follow saved changes
          onBlur={(e) => {
            const n = minutes(e.target.value, max);
            if (n === null) e.target.value = String(pomo[key]);
            else if (n !== pomo[key]) savePrefs({ pomodoro: { ...pomo, [key]: n } });
          }}
        />
        {unit}
      </span>
    </label>
  );

  const style = saved.style || "pill";
  const hideApps = saved.hide_apps ?? [];
  const setWindow = (patch: Partial<Saved>, args: Record<string, unknown>) => {
    setSaved((s) => ({ ...s, ...patch }));
    invoke("set_window", args);
  };

  const bar = { ...TASKBAR_DEFAULTS, ...saved.taskbar };
  const setTaskbar = (patch: Partial<typeof bar>) => {
    setSaved((s) => ({ ...s, taskbar: { ...bar, ...patch } }));
    invoke("set_taskbar", patch);
  };
  // Icon size lives with the dock (it saves it when its handle is dragged), not in settings.json.
  const [dockSize, setDockSize] = useState(100);

  const [dockProblem, setDockProblem] = useState<string | null>(null); // why the dock is on but did not start

  // Windows' own taskbar settings, read from and written to Windows (skin.rs).
  const [win, setWin] = useState<Record<string, number> | null>(null);
  const dark = bar.auto ? !win?.Light : bar.dark; // the glass showing now
  const hide = !win?.AutoHide ? 0 : bar.on && bar.smart ? 1 : 2; // smart hide is the dock's, on top of Windows' auto-hide
  const setWinBar = (name: string, value: number) => {
    setWin((w) => (w ? { ...w, [name]: value } : w));
    invoke("set_windows_taskbar", { name, value }).catch(() => invoke<Record<string, number>>("windows_taskbar").then(setWin, () => {}));
  };

  const [page, setPage] = useState<Page>(load);
  // The dock's handle and Windows' own Settings change these too, and neither tells this window: read
  // them again each second while the page shows.
  useEffect(() => {
    const read = () => {
      if (document.hidden) return;
      invoke<number>("dock_size").then(setDockSize, () => {});
      invoke<Record<string, number>>("windows_taskbar").then(setWin, () => {});
      invoke<string | null>("dock_problem").then(setDockProblem, () => {});
    };
    read();
    if (page !== "taskbar") return;
    const t = setInterval(read, 1000);
    return () => clearInterval(t);
  }, [page]);
  const [query, setQuery] = useState("");
  const [version, setVersion] = useState("");
  // The tray's update item, mirrored: [text, clickable]. null: the Store updates this copy.
  const [update, setUpdate] = useState<[string, boolean] | null | undefined>(undefined);
  useEffect(() => {
    getVersion().then(setVersion, () => {});
    invoke<[string, boolean] | null>("update_status").then(setUpdate, () => setUpdate(null));
    const un = listen<[string, boolean]>("update_status", (e) => setUpdate(e.payload));
    return () => void un.then((f) => f());
  }, []);
  const go = (p: Page) => {
    setPage(p);
    try {
      localStorage.setItem("settings-page", p);
    } catch {}
  };
  // Not in the Store version: Windows gives a packaged app its own copy of the registry, so nothing
  // on the Taskbar page would reach Explorer, and the package has no dock DLL (scripts/msix.ps1).
  const here = update === null ? PAGES.filter((p) => p[0] !== "taskbar") : PAGES;
  // Searching narrows the sidebar to the pages that mention it, and shows the first of them.
  const q = query.trim().toLowerCase();
  const found = q ? here.filter(([, title, , words]) => `${title} ${words}`.toLowerCase().includes(q)) : here;
  const shown = found.some((p) => p[0] === page) ? page : found[0]?.[0];
  const title = PAGES.find((p) => p[0] === shown)?.[1];

  const onCount = FEATURES.filter((f) => !saved.off.includes(f[0])).length;
  const pages: Record<Page, React.ReactNode> = {
    look: (
      <>
        <Preview style={style} prefs={prefs} pet={!saved.off.includes("pet")} />
        <div className="looks" role="radiogroup" aria-label="Look">
          {STYLES.map(([id, label, help]) => (
            <label key={id} className={`look${style === id ? " on" : ""}`}>
              <input type="radio" name="style" className="sr" checked={style === id} onChange={() => setWindow({ style: id }, { style: id })} />
              <span className={`look-art ${id}`} aria-hidden="true">
                <span />
              </span>
              <span className="item-label">{label}</span>
              <span className="item-help">{help}</span>
            </label>
          ))}
        </div>
        <h3 className="group-title">Material</h3>
        {/* Each over a busy and a white backdrop: see-through looks differ most between the two. */}
        <div className="looks" role="radiogroup" aria-label="Material">
          {MATERIALS.map(([id, label, help]) => (
            <label key={id} className={`look${prefs.material === id ? " on" : ""}`}>
              <input type="radio" name="material" className="sr" checked={prefs.material === id} onChange={() => savePrefs({ material: id, seeThrough: null, frost: null })} />
              <span className={`look-art mat-art ${style} m-${id}`} aria-hidden="true">
                <span />
              </span>
              <span className="item-label">{label}</span>
              <span className="item-help">{help}</span>
            </label>
          ))}
        </div>
        {prefs.material !== "black" && (
          <div className="card">
            {/* The island follows as you drag; the preview above shows it too. */}
            <Row label="See-through" help="How much of what's behind shows">
              <input
                type="range"
                min={0}
                max={100}
                aria-label="See-through"
                value={prefs.seeThrough ?? LOOKS[prefs.material].see}
                onChange={(e) => savePrefs({ seeThrough: Number(e.target.value) })}
              />
            </Row>
            <Row label="Frost" help="Clear glass to a milky haze">
              <input
                type="range"
                min={0}
                max={100}
                aria-label="Frost"
                value={prefs.frost ?? LOOKS[prefs.material].frost}
                onChange={(e) => savePrefs({ frost: Number(e.target.value) })}
              />
            </Row>
          </div>
        )}
        <div className="card">
          <Row label="Space above the island" help={style === "notch" ? "None: the notch sits on the edge" : `${saved.top_gap ?? 6} px`}>
            <input
              type="range"
              min={0}
              max={40}
              aria-label="Space above the island"
              disabled={style === "notch"}
              value={saved.top_gap ?? 6}
              onChange={(e) => setWindow({ top_gap: Number(e.target.value) }, { topGap: Number(e.target.value) })} // moves within a second
            />
          </Row>
          <Row label="Open the island" help={prefs.openOn === "click" ? "Hovering shows a preview first" : "Hovering opens it all the way"}>
            <div className="seg" role="radiogroup" aria-label="Open the island">
              {(["click", "hover"] as const).map((o) => (
                <label key={o} className={prefs.openOn === o ? "on" : ""}>
                  <input type="radio" name="open" className="sr" checked={prefs.openOn === o} onChange={() => savePrefs({ openOn: o })} />
                  {o === "click" ? "On click" : "On hover"}
                </label>
              ))}
            </div>
          </Row>
          <Row
            label="At rest, show"
            help={
              prefs.showTime || prefs.showDot || !saved.off.includes("pet")
                ? "Music, a muted mic and alerts show either way"
                : "Plain black. Music, a muted mic and alerts show either way"
            }
          >
            <div className="seg multi" role="group" aria-label="At rest, show">
              {(
                [
                  ["Time", prefs.showTime, (on: boolean) => savePrefs({ showTime: on })],
                  ["Dot", prefs.showDot, (on: boolean) => savePrefs({ showDot: on })],
                  ["Pet", !saved.off.includes("pet"), (on: boolean) => setFeature("pet", on)],
                ] as const
              ).map(([label, on, set]) => (
                <label key={label} className={on ? "on" : ""}>
                  <input type="checkbox" className="sr" checked={on} onChange={(e) => set(e.target.checked)} />
                  {label}
                </label>
              ))}
            </div>
          </Row>
          <Row label="Accent" help="The dot, switches and buttons in the island">
            <div className="swatches" role="radiogroup" aria-label="Accent">
              {ACCENTS.map(([id, label, color]) => (
                <label key={id} className={prefs.accent === id ? "on" : ""} title={label}>
                  <input type="radio" name="accent" className="sr" checked={prefs.accent === id} onChange={() => savePrefs({ accent: id })} aria-label={label} />
                  <span className={`swatch-${id}`} style={id === "glass" ? undefined : { background: color }} />
                </label>
              ))}
            </div>
          </Row>
          <Row label="Moving to another screen" help="How the island follows the mouse to another screen">
            <div className="seg" role="radiogroup" aria-label="Moving to another screen">
              {MOVES.map(([id, label]) => (
                <label key={id} className={prefs.move === id ? "on" : ""}>
                  <input type="radio" name="move" className="sr" checked={prefs.move === id} onChange={() => savePrefs({ move: id })} />
                  {label}
                </label>
              ))}
            </div>
          </Row>
        </div>
      </>
    ),
    taskbar: (
      <>
        <div className="card">
          <Switch
            label="Glass dock taskbar"
            help={
              <>
                Turns your taskbar into a glass dock, with the tray and clock in their own pill. The normal taskbar comes back when Pulo quits.
                {bar.on && dockProblem && <span className="warn" role="status"> The dock couldn't start: {dockProblem}.</span>}
              </>
            }
            checked={bar.on}
            onChange={(on) => setTaskbar({ on })}
          />
        </div>
        {/* Everything below only means something with the dock on: one switch disables it all. */}
        <fieldset className="deps" disabled={!bar.on}>
          <legend className="sr">Dock options</legend>
          <DockPreview bar={{ ...bar, dark }} size={dockSize} />
          <h3 className="group-title">Look</h3>
          <div className="card">
            <Row label="Glass" help={bar.auto ? `Follows the Windows theme, ${dark ? "dark" : "light"} right now` : dark ? "Dark, like a terminal's blurred background" : "Frosted white, like the macOS dock"}>
              <div className="seg" role="radiogroup" aria-label="Glass">
                {([["Auto", { auto: true }], ["Dark", { auto: false, dark: true }], ["Light", { auto: false, dark: false }]] as const).map(([name, set]) => {
                  const on = name === (bar.auto ? "Auto" : bar.dark ? "Dark" : "Light");
                  return (
                    <label key={name} className={on ? "on" : ""}>
                      <input type="radio" name="glass" className="sr" checked={on} onChange={() => setTaskbar(set)} />
                      {name}
                    </label>
                  );
                })}
              </div>
            </Row>
            <Row label="Tint" help={`${Math.max(bar.tint, minTint(dark, bar.blur))}%. Higher hides more of what's behind, so icons and the clock stand out`}>
              <input type="range" min={minTint(dark, bar.blur)} max={95} step={5} aria-label="Tint" value={Math.max(bar.tint, minTint(dark, bar.blur))} onChange={(e) => setTaskbar({ tint: Number(e.target.value) })} />
            </Row>
            <Row label="Icon size" help={`${dockSize}%. Or point at the dock's right end and drag the line there up or down`}>
              <input
                type="range"
                min={75}
                max={125}
                aria-label="Icon size"
                value={dockSize}
                onChange={(e) => {
                  const size = Number(e.target.value);
                  setDockSize(size);
                  invoke("set_dock_size", { size });
                }}
              />
            </Row>
            <Switch
              label="Blur what's behind"
              help="Real glass. With more than one screen, screenshots and screen sharing leave the taskbar out while it's on."
              checked={bar.blur}
              onChange={(blur) => setTaskbar({ blur })}
            />
          </div>
          <h3 className="group-title">Hover</h3>
          <div className="card">
            <Row label="On hover" help={bar.glide ? "A glass tile glides to the icon under the mouse, and the icon tilts" : "Icons grow under the mouse, as on a Mac"}>
              <div className="seg" role="radiogroup" aria-label="On hover">
                {([true, false] as const).map((g) => (
                  <label key={String(g)} className={bar.glide === g ? "on" : ""}>
                    <input type="radio" name="hover" className="sr" checked={bar.glide === g} onChange={() => setTaskbar({ glide: g })} />
                    {g ? "Glide" : "Magnify"}
                  </label>
                ))}
              </div>
            </Row>
            {!bar.glide && (
              <Row label="Magnification" help={bar.magnify ? `Icons grow up to ${bar.magnify}% under the mouse` : "Off"}>
                <input type="range" min={0} max={60} step={5} aria-label="Magnification" value={bar.magnify} onChange={(e) => setTaskbar({ magnify: Number(e.target.value) })} />
              </Row>
            )}
          </div>
        </fieldset>
        {win && (
          <>
            <h3 className="group-title">Windows taskbar</h3>
            <div className="card">
              <Row label="Position" help="The edge of the screen it sits on">
                <Choice label="Position" value={win.TaskbarLocation} options={[[3, "Bottom"], [1, "Top"], [0, "Left"], [2, "Right"]]} onChange={(v) => setWinBar("TaskbarLocation", v)} />
              </Row>
              <Row label="Hide the taskbar" help={win.TaskbarLocation === 3 ? HIDE_HELP[hide] : "Windows can only hide it at the bottom of the screen"}>
                {win.TaskbarLocation === 3 && <Choice
                  label="Hide the taskbar"
                  value={hide}
                  options={bar.on ? [[0, "Never"], [1, "When covered"], [2, "Always"]] : [[0, "Never"], [2, "Always"]]}
                  onChange={(v) => {
                    if (bar.on) setTaskbar({ smart: v === 1 });
                    if (!!win.AutoHide !== v > 0) setWinBar("AutoHide", +(v > 0)); // Windows takes a second or two over it
                  }}
                />}
              </Row>
              <Row label="Alignment" help="Where the apps sit along the taskbar">
                <Choice label="Alignment" value={win.TaskbarAl} options={[[0, "Left"], [1, "Center"]]} onChange={(v) => setWinBar("TaskbarAl", v)} />
              </Row>
              <Row label="Search">
                <Choice
                  label="Search"
                  value={win.SearchboxTaskbarMode}
                  options={[[0, "Hide"], [1, "Icon"], [3, "Icon and label"], [2, "Box"]]}
                  onChange={(v) => setWinBar("SearchboxTaskbarMode", v)}
                />
              </Row>
              <Row label="Combine buttons" help="Several windows of one app share a button">
                <Choice label="Combine buttons" value={win.TaskbarGlomLevel} options={[[0, "Always"], [1, "When full"], [2, "Never"]]} onChange={(v) => setWinBar("TaskbarGlomLevel", v)} />
              </Row>
              <Switch label="Show on all displays" checked={!!win.MMTaskbarEnabled} onChange={(on) => setWinBar("MMTaskbarEnabled", +on)} />
              <Switch label="Task view button" checked={!!win.ShowTaskViewButton} onChange={(on) => setWinBar("ShowTaskViewButton", +on)} />
              <Switch label="Badges on apps" help="Counts, such as unread messages" checked={!!win.TaskbarBadges} onChange={(on) => setWinBar("TaskbarBadges", +on)} />
              <Switch label="Flashing on apps" help="An app that needs you flashes its button" checked={!!win.TaskbarFlashing} onChange={(on) => setWinBar("TaskbarFlashing", +on)} />
              <Switch label="Far corner shows the desktop" checked={!!win.TaskbarSd} onChange={(on) => setWinBar("TaskbarSd", +on)} />
            </div>
          </>
        )}
      </>
    ),
    behavior: (
      <div className="card">
        <Switch
          label="Start Pulo with Windows"
          checked={autostart}
          onChange={(on) => {
            setAutostart(on);
            invoke("set_autostart", { on });
          }}
        />
        <Switch
          label="Hide until the mouse comes near"
          help="Tucks into the top edge, leaving a thin line. It does this on its own over fullscreen videos too."
          checked={!!saved.auto_hide}
          onChange={(on) => setWindow({ auto_hide: on }, { autoHide: on })}
        />
        {!saved.auto_hide && (
          <Switch
            label="Tuck away when idle"
            help="After a minute without the mouse on it, it slides into the top edge until you point at it. Alerts still come out."
            checked={prefs.idleTuck}
            onChange={(on) => savePrefs({ idleTuck: on })}
          />
        )}
        <Switch
          label="Hide over full-screen videos"
          help="And other full-screen apps. Off, it tucks into the top edge over them instead. It always hides during a slideshow. Either way, Ctrl+Alt+Space brings it out."
          checked={!!saved.hide_fullscreen}
          onChange={(on) => setWindow({ hide_fullscreen: on }, { hideFullscreen: on })}
        />
        <Switch
          label="Hide over browsers"
          help="While Chrome, Edge, Firefox, Brave, Opera, Vivaldi or another browser is in front, so it never covers your tabs. Ctrl+Alt+Space still brings it out."
          checked={!!saved.hide_browsers}
          onChange={(on) => setWindow({ hide_browsers: on }, { hideBrowsers: on })}
        />
        <Switch
          label="Hide over maximized windows"
          help="While the app in front fills the screen the island is on."
          checked={!!saved.hide_maximized}
          onChange={(on) => setWindow({ hide_maximized: on }, { hideMaximized: on })}
        />
        <Row label="Hide over other apps" help="To add one, right-click the island while that app is in front, then Hide → Over that app.">
          <span />
        </Row>
        {hideApps.map((a) => (
          <Row key={a.exe} label={a.name} help={`${a.exe}.exe`}>
            <button
              type="button"
              onClick={() => {
                const list = hideApps.filter((x) => x.exe !== a.exe);
                setWindow({ hide_apps: list }, { hideApps: list });
              }}
            >
              Remove
            </button>
          </Row>
        ))}
        <Switch
          label="Click through the island"
          help="Clicks go to what's under the closed island, and it fades while the mouse is over it. Hold Ctrl to use it, or press Ctrl+Alt+Space."
          checked={!!saved.click_through}
          onChange={(on) => setWindow({ click_through: on }, { clickThrough: on })}
        />
        <Switch
          label="Show in screenshots"
          help="Off: screenshots, recordings and screen sharing leave it out."
          checked={!!saved.show_in_screenshots}
          onChange={(on) => setWindow({ show_in_screenshots: on }, { showInScreenshots: on })}
        />
      </div>
    ),
    features: (
      <>
        <p className="help">Turning one off removes it from the island right away. Its background work stops the next time Pulo starts.</p>
        <div className="card">
          <Row label={`${onCount} of ${FEATURES.length} on`} help={<Bar n={onCount} of={FEATURES.length} />}>
            <span className="buttons">
              {undo && (
                <button type="button" onClick={() => {
                    saveOff(undo);
                    setUndo(null);
                  }}
                >
                  Undo
                </button>
              )}
              <button type="button" disabled={onCount === FEATURES.length} onClick={() => setAll([])}>
                Turn all on
              </button>
              <button type="button" disabled={onCount === 0} onClick={() => setAll(FEATURES.map((f) => f[0]))}>
                Turn all off
              </button>
            </span>
          </Row>
        </div>
        <h3 className="group-title">Start from a set</h3>
        <div className="looks">
          {PRESETS.map(([id, label, help, on]) => {
            const off = FEATURES.map((f) => f[0]).filter((f) => !on.includes(f));
            const current = off.length === saved.off.length && off.every((f) => saved.off.includes(f));
            return (
              <button key={id} type="button" className={`look preset${current ? " on" : ""}`} aria-pressed={current} onClick={() => setAll(off)}>
                <span className="item-label">{label}</span>
                <span className="item-help">{help}</span>
              </button>
            );
          })}
        </div>
        <p className="help">A set turns on what it lists and turns off the rest. Every feature stays a switch away below.</p>
        {Object.entries(GROUPS).map(([group, name]) => {
          const list = FEATURES.filter((f) => f[3] === group);
          const n = list.filter((f) => !saved.off.includes(f[0])).length;
          return (
            <div key={group} className="card">
              <div className="item group-head">
                <span className="item-label">{name}</span>
                <span className="count">
                  {n}/{list.length}
                </span>
                <Bar n={n} of={list.length} />
              </div>
              {list.map(([id, label, help, , cost]) => (
                <Fragment key={id}>
                  <Switch
                    label={label}
                    help={
                      <>
                        {help}
                        {id === "hotkey" && !hotkeyOk && <span className="warn"> Another app is using this shortcut, so it won't work until that app lets go of it and Pulo restarts.</span>}
                        <span className="cost">{COST[cost]}</span>
                      </>
                    }
                    checked={!saved.off.includes(id)}
                    onChange={(on) => setFeature(id, on)}
                  />
                  {id === "media" && (
                    <Switch
                      sub
                      label="Show synced lyrics"
                      help="Looks up each song on lrclib.net, which receives its title, artist and length. Nothing else is sent."
                      checked={saved.lyrics}
                      disabled={saved.off.includes("media")}
                      onChange={(on) => {
                        setSaved((s) => ({ ...s, lyrics: on }));
                        invoke("set_lyrics", { on });
                      }}
                    />
                  )}
                </Fragment>
              ))}
            </div>
          );
        })}
      </>
    ),
    tabs: (
      <>
        <p className="help">The order of the tabs in the open island. Tabs of features that are off are left out.</p>
        <ol className="card order">
          {prefs.tabs.map((t, i) => {
            const move = (by: number) => {
              const tabs = [...prefs.tabs];
              [tabs[i], tabs[i + by]] = [tabs[i + by], tabs[i]];
              savePrefs({ tabs });
            };
            return (
              <li key={t} className="item">
                <span className="order-n" aria-hidden="true">
                  {i + 1}
                </span>
                <span className="item-label">{TAB_LABEL[t]}</span>
                <button type="button" className="ghost" aria-label={`Move ${TAB_LABEL[t]} up`} disabled={i === 0} onClick={() => move(-1)}>
                  <Chevron up />
                </button>
                <button type="button" className="ghost" aria-label={`Move ${TAB_LABEL[t]} down`} disabled={i === prefs.tabs.length - 1} onClick={() => move(1)}>
                  <Chevron />
                </button>
              </li>
            );
          })}
        </ol>
      </>
    ),
    shortcuts: (
      <>
        <p className="help">Buttons on either side of the open island. Clipboard, Calculator, Volume mixer and Screenshot open inside the island.</p>
        <div className="card columns">
          {(["left", "right"] as const).map((side) => (
            <div key={side}>
              <h3>{side === "left" ? "Left" : "Right"}</h3>
              {Array.from({ length: MAX_SHORTCUTS }, (_, slot) => {
                const cur = prefs[side][slot] ?? "";
                // Slots fill top-down, so only offer the next empty one.
                if (slot > prefs[side].length) return null;
                return (
                  <select key={slot} aria-label={`${side} shortcut ${slot + 1}`} value={cur} onChange={(e) => setShortcut(side, slot, e.target.value)}>
                    <option value="">None</option>
                    {Object.entries(SHORTCUTS).map(([id, label]) => (
                      <option key={id} value={id} disabled={id !== cur && (prefs.left.includes(id) || prefs.right.includes(id))}>
                        {label}
                      </option>
                    ))}
                  </select>
                );
              })}
            </div>
          ))}
        </div>
      </>
    ),
    focus: (
      <div className="card">
        {pomoField("focus", "Focus", "minutes", 180)}
        {pomoField("short", "Short break", "minutes", 60)}
        {pomoField("long", "Long break", "minutes", 120)}
        {pomoField("every", "Long break every", "rounds", 12)}
        <Switch label="Start the next phase automatically" checked={pomo.auto} onChange={(on) => savePrefs({ pomodoro: { ...pomo, auto: on } })} />
      </div>
    ),
    calendar: (
      <form className="card pad" onSubmit={saveCalendar}>
        <label htmlFor="cal" className="item-label">
          Calendar link
        </label>
        <div className="row">
          <input
            id="cal"
            type="url"
            placeholder="https://… .ics or webcal://…"
            value={url}
            onChange={(e) => setUrl(e.target.value)}
            spellCheck={false}
            aria-describedby="cal-help cal-status"
          />
          <button type="submit" className="primary" disabled={busy}>
            Save
          </button>
        </div>
        <p id="cal-status" className={`status${status?.error ? " error" : ""}`} role="status">
          {status?.text}
        </p>
        <p id="cal-help" className="help">
          Paste your calendar's private iCal address. It's read-only and refreshes every 10 minutes.
          <br />
          <b>Google Calendar:</b> Settings → your calendar → Integrate calendar → Secret address in iCal format.
          <br />
          <b>Outlook:</b> Settings → Calendar → Shared calendars → Publish a calendar → ICS link.
        </p>
      </form>
    ),
    about: (
      <div className="card">
        <Row label="Pulo" help={version ? `Version ${version}` : undefined}>
          <span />
        </Row>
        {update !== undefined && (
          <Row
            label="Updates"
            help={
              update === null
                ? "The Microsoft Store keeps Pulo up to date"
                : update[0].startsWith("Install")
                  ? "A new version is ready. Pulo restarts to install it."
                  : update[0].startsWith("Update failed")
                    ? "The update didn't install"
                    : update[0] === "Check for updates"
                      ? "Pulo checks once a day"
                      : update[0] // Checking… / Pulo is up to date / Updating…
            }
          >
            {update && (
              <button type="button" disabled={!update[1]} onClick={() => invoke("update_click")}>
                {update[0].startsWith("Install") ? update[0] : update[0].startsWith("Update failed") ? "Retry" : update[0] === "Updating…" ? "Updating…" : "Check now"}
              </button>
            )}
          </Row>
        )}
        {update && (
          <Switch
            label="Install updates automatically"
            help="When a new version is found, Pulo installs it and restarts, but only while the island is closed"
            checked={prefs.autoUpdate}
            onChange={(on) => savePrefs({ autoUpdate: on })}
          />
        )}
        <Row label="Source code" help="github.com/PatriusCastro/pulo">
          <button type="button" onClick={() => invoke("open_path", { path: "https://github.com/PatriusCastro/pulo" })}>
            Open
          </button>
        </Row>
        <Row label="Report a problem" help="Opens a new issue on GitHub">
          <button type="button" onClick={() => invoke("open_path", { path: "https://github.com/PatriusCastro/pulo/issues/new" })}>
            Report
          </button>
        </Row>
      </div>
    ),
  };

  return (
    <div className="shell">
      <nav className="nav" aria-label="Settings pages">
        <div className="nav-head">Pulo settings</div>
        <label className="search">
          <Icon d={ICONS.search} size={14} />
          <input type="search" placeholder="Find a setting" aria-label="Find a setting" value={query} onChange={(e) => setQuery(e.target.value)} />
        </label>
        {found.map(([id, label, icon]) => (
          <button key={id} type="button" className={`nav-item${id === shown ? " on" : ""}`} aria-current={id === shown ? "page" : undefined} onClick={() => go(id)}>
            <Icon d={icon} size={16} />
            {label}
          </button>
        ))}
        {!found.length && <p className="nav-none">No settings match “{query.trim()}”</p>}
      </nav>
      <main className="pane" key={shown}>
        {shown && (
          <>
            <h1>{title}</h1>
            {pages[shown]}
          </>
        )}
      </main>
    </div>
  );
}
