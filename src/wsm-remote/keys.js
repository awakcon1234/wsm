// Browser KeyboardEvent.code -> XT scancode (0xE0-prefixed codes as 0xE0xx). QEMU's extended key
// event carries the scancode, so the Mac gets the physical key whatever the browser's layout.
// QEMU maps Meta to the Mac's Command key and Alt to Option.

export const XT = {
  Escape: 0x01, Digit1: 0x02, Digit2: 0x03, Digit3: 0x04, Digit4: 0x05, Digit5: 0x06, Digit6: 0x07,
  Digit7: 0x08, Digit8: 0x09, Digit9: 0x0a, Digit0: 0x0b, Minus: 0x0c, Equal: 0x0d, Backspace: 0x0e,
  Tab: 0x0f, KeyQ: 0x10, KeyW: 0x11, KeyE: 0x12, KeyR: 0x13, KeyT: 0x14, KeyY: 0x15, KeyU: 0x16,
  KeyI: 0x17, KeyO: 0x18, KeyP: 0x19, BracketLeft: 0x1a, BracketRight: 0x1b, Enter: 0x1c,
  ControlLeft: 0x1d, KeyA: 0x1e, KeyS: 0x1f, KeyD: 0x20, KeyF: 0x21, KeyG: 0x22, KeyH: 0x23,
  KeyJ: 0x24, KeyK: 0x25, KeyL: 0x26, Semicolon: 0x27, Quote: 0x28, Backquote: 0x29,
  ShiftLeft: 0x2a, Backslash: 0x2b, KeyZ: 0x2c, KeyX: 0x2d, KeyC: 0x2e, KeyV: 0x2f, KeyB: 0x30,
  KeyN: 0x31, KeyM: 0x32, Comma: 0x33, Period: 0x34, Slash: 0x35, ShiftRight: 0x36,
  NumpadMultiply: 0x37, AltLeft: 0x38, Space: 0x39, CapsLock: 0x3a,
  F1: 0x3b, F2: 0x3c, F3: 0x3d, F4: 0x3e, F5: 0x3f, F6: 0x40, F7: 0x41, F8: 0x42, F9: 0x43, F10: 0x44,
  NumLock: 0x45, ScrollLock: 0x46, Numpad7: 0x47, Numpad8: 0x48, Numpad9: 0x49, NumpadSubtract: 0x4a,
  Numpad4: 0x4b, Numpad5: 0x4c, Numpad6: 0x4d, NumpadAdd: 0x4e, Numpad1: 0x4f, Numpad2: 0x50,
  Numpad3: 0x51, Numpad0: 0x52, NumpadDecimal: 0x53, IntlBackslash: 0x56, F11: 0x57, F12: 0x58,
  NumpadEqual: 0x59, F13: 0x64, F14: 0x65, F15: 0x66, F16: 0x67, F17: 0x68, F18: 0x69, F19: 0x6a,
  IntlRo: 0x73, IntlYen: 0x7d, NumpadComma: 0x7e,
  NumpadEnter: 0xe01c, ControlRight: 0xe01d, AudioVolumeMute: 0xe020, AudioVolumeDown: 0xe02e,
  AudioVolumeUp: 0xe030, NumpadDivide: 0xe035, PrintScreen: 0xe037, AltRight: 0xe038,
  Home: 0xe047, ArrowUp: 0xe048, PageUp: 0xe049, ArrowLeft: 0xe04b, ArrowRight: 0xe04d, End: 0xe04f,
  ArrowDown: 0xe050, PageDown: 0xe051, Insert: 0xe052, Delete: 0xe053,
  MetaLeft: 0xe05b, MetaRight: 0xe05c, OSLeft: 0xe05b, OSRight: 0xe05c, ContextMenu: 0xe05d,
};

// QEMU's wire form: 0xE0xx -> 0x80 | xx.
export function qemuKeycode(code) {
  const xt = XT[code];
  if (!xt) return 0;
  return (xt >> 8) === 0xe0 ? (xt & 0x7f) | 0x80 : xt;
}

// Keysyms for keys without a scancode path (only used if QEMU lacks extended key events).
const SPECIAL_KEYSYMS = {
  Backspace: 0xff08, Tab: 0xff09, Enter: 0xff0d, Escape: 0xff1b, Delete: 0xffff, Home: 0xff50,
  ArrowLeft: 0xff51, ArrowUp: 0xff52, ArrowRight: 0xff53, ArrowDown: 0xff54, PageUp: 0xff55,
  PageDown: 0xff56, End: 0xff57, Insert: 0xff63, ShiftLeft: 0xffe1, ShiftRight: 0xffe2,
  ControlLeft: 0xffe3, ControlRight: 0xffe4, MetaLeft: 0xffe7, MetaRight: 0xffe8, AltLeft: 0xffe9,
  AltRight: 0xffea, CapsLock: 0xffe5, F1: 0xffbe, F2: 0xffbf, F3: 0xffc0, F4: 0xffc1, F5: 0xffc2,
  F6: 0xffc3, F7: 0xffc4, F8: 0xffc5, F9: 0xffc6, F10: 0xffc7, F11: 0xffc8, F12: 0xffc9,
};

export function keysymOf(e) {
  if (SPECIAL_KEYSYMS[e.code]) return SPECIAL_KEYSYMS[e.code];
  if (e.key && [...e.key].length === 1) {
    const cp = e.key.codePointAt(0);
    return cp < 0x100 ? cp : 0x01000000 | cp;
  }
  return 0;
}

// Shortcuts the browser itself would take (or that a Windows keyboard can't type), sent as
// sequences of codes: press in order, release in reverse.
export const SHORTCUTS = [
  { label: "⌘ Tab — switch apps", codes: ["MetaLeft", "Tab"] },
  { label: "⌘ Space — Spotlight", codes: ["MetaLeft", "Space"] },
  { label: "⌘ Q — quit app", codes: ["MetaLeft", "KeyQ"] },
  { label: "⌘ W — close window", codes: ["MetaLeft", "KeyW"] },
  { label: "⌘ N — new window", codes: ["MetaLeft", "KeyN"] },
  { label: "⌘ T — new tab", codes: ["MetaLeft", "KeyT"] },
  { label: "⌘ H — hide app", codes: ["MetaLeft", "KeyH"] },
  { label: "⌘ ` — next window", codes: ["MetaLeft", "Backquote"] },
  { label: "⌃ ↑ — Mission Control", codes: ["ControlLeft", "ArrowUp"] },
  { label: "⌃ ← — previous Space", codes: ["ControlLeft", "ArrowLeft"] },
  { label: "⌃ → — next Space", codes: ["ControlLeft", "ArrowRight"] },
  { label: "⌘ ⌥ Esc — Force Quit", codes: ["MetaLeft", "AltLeft", "Escape"] },
  { label: "⌘ ⇧ 3 — screenshot", codes: ["MetaLeft", "ShiftLeft", "Digit3"] },
  { label: "⌘ ⇧ 4 — screenshot area", codes: ["MetaLeft", "ShiftLeft", "Digit4"] },
  { label: "⌘ ⇧ 5 — screenshot tools", codes: ["MetaLeft", "ShiftLeft", "Digit5"] },
  { label: "⌃ ⌘ Q — lock screen", codes: ["ControlLeft", "MetaLeft", "KeyQ"] },
  { label: "⌘ ⌃ F — full screen", codes: ["MetaLeft", "ControlLeft", "KeyF"] },
];

// Named keys of on-screen keyboards, which report no KeyboardEvent.code.
export const KEY_TO_CODE = {
  Enter: "Enter", Backspace: "Backspace", Tab: "Tab", Escape: "Escape", Delete: "Delete",
  ArrowLeft: "ArrowLeft", ArrowRight: "ArrowRight", ArrowUp: "ArrowUp", ArrowDown: "ArrowDown",
  Home: "Home", End: "End", PageUp: "PageUp", PageDown: "PageDown",
};

// A typed character -> the key that makes it on a US layout (text from on-screen keyboards).
const PLAIN = {
  " ": "Space", "\n": "Enter", "\t": "Tab", "-": "Minus", "=": "Equal", "[": "BracketLeft", "]": "BracketRight",
  "\\": "Backslash", ";": "Semicolon", "'": "Quote", "`": "Backquote", ",": "Comma", ".": "Period", "/": "Slash",
};
const SHIFTED = {
  "!": "Digit1", "@": "Digit2", "#": "Digit3", "$": "Digit4", "%": "Digit5", "^": "Digit6", "&": "Digit7",
  "*": "Digit8", "(": "Digit9", ")": "Digit0", "_": "Minus", "+": "Equal", "{": "BracketLeft", "}": "BracketRight",
  "|": "Backslash", ":": "Semicolon", '"': "Quote", "~": "Backquote", "<": "Comma", ">": "Period", "?": "Slash",
};

export function charToKey(ch) {
  if (ch >= "a" && ch <= "z") return { code: "Key" + ch.toUpperCase(), shift: false };
  if (ch >= "A" && ch <= "Z") return { code: "Key" + ch, shift: true };
  if (ch >= "0" && ch <= "9") return { code: "Digit" + ch, shift: false };
  if (PLAIN[ch]) return { code: PLAIN[ch], shift: false };
  if (SHIFTED[ch]) return { code: SHIFTED[ch], shift: true };
  return null;
}
