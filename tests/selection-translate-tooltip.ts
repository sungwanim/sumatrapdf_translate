// Alt+T shows the translation in a tooltip above the selection, not in the
// Translate dialog. Ctrl+C copies it; Esc, a click and the wheel close it. Uses the Custom AI engine with a fake OpenAI-compatible
// server, so no external service is needed.
//
// orig only: ng still opens the dialog.
// Run: bun tests/selection-translate-tooltip.ts [--no-build]

import { join } from "node:path";
import { cmdId, ROOT, runStandalone, USE_NG, writeAppdata } from "./util.ts";
import { killAndWait, launchControlled, sendCommand } from "./win-automation.ts";
import {
  enumWindows,
  getClassName,
  getWindowPid,
  getWindowRect,
  getWindowText,
  getWindowTextFull,
  isWindowVisible,
  postKeyWithModifier,
  postMessage,
  setClipboardText,
  sleep,
} from "./winapi.ts";

const VK_MENU = 0x12;
const VK_T = 0x54;
const VK_ESCAPE = 0x1b;
const VK_C = 0x43;
const VK_CONTROL = 0x11;
const WM_KEYDOWN = 0x0100;
const WM_LBUTTONDOWN = 0x0201;
const WM_LBUTTONUP = 0x0202;
const WM_MOUSEWHEEL = 0x020a;
const kWheelDelta = 120;
// window class of the translation tooltip
const kTooltipClass = "SUMATRA_PDF_TRANSLATE_TOOLTIP";

type Rect = { left: number; top: number; right: number; bottom: number };

const tipText = (h: number) => getWindowTextFull(h);

function clipboardText(): string {
  const r = Bun.spawnSync(["powershell", "-NoProfile", "-Command", "Get-Clipboard"]);
  return r.stdout.toString();
}

function findWindow(pid: number, pred: (h: number) => boolean): number {
  let found = 0;
  enumWindows((h) => {
    if (getWindowPid(h) === pid && isWindowVisible(h) && pred(h)) {
      found = h;
      return false;
    }
    return true;
  });
  return found;
}

const findTooltip = (pid: number) => findWindow(pid, (h) => getClassName(h) === kTooltipClass);
const findDialog = (pid: number, frame: number) =>
  findWindow(pid, (h) => h !== frame && getWindowText(h) === "Translate");

async function waitFor(what: string, cond: () => boolean, ms = 8000): Promise<void> {
  const deadline = Date.now() + ms;
  while (Date.now() < deadline) {
    if (cond()) return;
    await sleep(100);
  }
  throw new Error(`selection-translate-tooltip: ${what}`);
}

// a posted key is sometimes dropped on this machine: press again until the tooltip shows
async function pressAltTUntilTooltip(pid: number, frame: number): Promise<number> {
  let tip = 0;
  for (let attempt = 0; attempt < 3 && !tip; attempt++) {
    const release = postKeyWithModifier(frame, VK_T, VK_MENU);
    await sleep(300);
    release();
    await waitFor("", () => (tip = findTooltip(pid)) !== 0, 3000).catch(() => {});
  }
  if (!tip) throw new Error("selection-translate-tooltip: Alt+T did not show the tooltip");
  return tip;
}

async function runApp(
  settings: string,
  env: Record<string, string>,
  body: (pid: number, frame: number, client: any) => Promise<void>,
) {
  const pdf = join(ROOT, "ext", "a-zlib", "zlib.3.pdf");
  const appdata = writeAppdata("selection-translate-tooltip", settings);
  const { proc, client, frame } = await launchControlled(["-appdata", appdata, pdf], { env });
  try {
    await client.waitForRenderIdle(30000);
    await body(proc.pid!, frame, client);
  } finally {
    client.close();
    await killAndWait(proc);
  }
}

export async function testit(): Promise<void> {
  if (USE_NG) {
    console.log("SKIP selection-translate-tooltip: orig only");
    return;
  }
  const secret = "local-test-key-not-for-a-real-provider";
  const worker = new Worker(new URL("./custom-ai-server.ts", import.meta.url).href);
  const message = () =>
    new Promise<{ port?: number; lastPrompt?: string }>((resolve) => (worker.onmessage = (e) => resolve(e.data)));
  const started = message();
  worker.postMessage({ secret });
  const port = (await started).port!;
  const env = { ...(process.env as Record<string, string>), SUMATRA_CUSTOM_AI_TEST_KEY: secret };
  const customAI = `CustomAI [\n BaseURL = http://127.0.0.1:${port}/v1\n ApiKeyEnv = SUMATRA_CUSTOM_AI_TEST_KEY\n Model = fixture-model\n]\n`;
  const settings = `TranslateToLang = Korean\nTranslateEngine = Custom AI\n${customAI}`;

  try {
    await runApp(settings, env, async (pid, frame, client) => {
      // no selection: no tooltip
      const release = postKeyWithModifier(frame, VK_T, VK_MENU);
      await sleep(300);
      release();
      await sleep(1000);
      if (findTooltip(pid)) throw new Error("selection-translate-tooltip: tooltip without a selection");

      await client.seedTextSelection(1);
      const tip = await pressAltTUntilTooltip(pid, frame);
      if (findDialog(pid, frame)) throw new Error("selection-translate-tooltip: Alt+T opened the dialog");
      await waitFor("the tooltip did not show the translation", () => tipText(tip).includes("你好 world"), 15000);

      const sent = message();
      worker.postMessage("lastPrompt");
      if (!((await sent).lastPrompt ?? "").includes("Korean")) throw new Error("prompt lacks the target language");

      // the tooltip is near the frame's document area and fully on screen
      const r: Rect = getWindowRect(tip);
      const f: Rect = getWindowRect(frame);
      if (r.right <= r.left || r.bottom <= r.top) throw new Error(`tooltip has no size: ${JSON.stringify(r)}`);
      if (r.left < f.left - 1 || r.right > f.right + 1 || r.top < f.top - 1 || r.bottom > f.bottom + 1) {
        throw new Error(`tooltip ${JSON.stringify(r)} is outside the window ${JSON.stringify(f)}`);
      }

      // Ctrl+C copies the translation and keeps the tooltip
      setClipboardText("before");
      const releaseCtrl = postKeyWithModifier(frame, VK_C, VK_CONTROL);
      await sleep(300);
      releaseCtrl();
      await waitFor("Ctrl+C did not copy the translation", () => clipboardText().includes("world"), 5000);
      if (!findTooltip(pid)) throw new Error("selection-translate-tooltip: Ctrl+C closed the tooltip");

      // the wheel, a click and Esc close the tooltip
      postMessage(frame, WM_MOUSEWHEEL, kWheelDelta << 16, 0);
      await waitFor("the wheel did not close the tooltip", () => findTooltip(pid) === 0, 3000);
      await pressAltTUntilTooltip(pid, frame);
      postMessage(frame, WM_LBUTTONDOWN, 0, 0);
      postMessage(frame, WM_LBUTTONUP, 0, 0);
      await waitFor("a click did not close the tooltip", () => findTooltip(pid) === 0, 3000);
      await client.seedTextSelection(1);
      await pressAltTUntilTooltip(pid, frame);
      postMessage(frame, WM_KEYDOWN, VK_ESCAPE, 1);
      await waitFor("Esc did not close the tooltip", () => findTooltip(pid) === 0, 3000);
    });

    // a failed translation shows an error in the tooltip: here Custom AI has no API key
    const noKeyEnv = { ...env, SUMATRA_CUSTOM_AI_TEST_KEY: "" };
    await runApp(settings, noKeyEnv, async (pid, frame, client) => {
      await client.seedTextSelection(1);
      const tip = await pressAltTUntilTooltip(pid, frame);
      await waitFor("the tooltip did not show the error", () => tipText(tip).includes("CustomAI.ApiKey"), 15000);
    });

    // the menu command opens the dialog and shows no tooltip
    await runApp(settings, env, async (pid, frame, client) => {
      await client.seedTextSelection(1);
      sendCommand(frame, cmdId("CmdTranslateSelection"));
      await waitFor("CmdTranslateSelection did not open the dialog", () => findDialog(pid, frame) !== 0);
      if (findTooltip(pid)) throw new Error("selection-translate-tooltip: the menu command showed a tooltip");
    });
  } finally {
    worker.postMessage("stop");
    await message();
    worker.terminate();
  }
  console.log("selection-translate-tooltip: OK");
}

if (import.meta.main) {
  await runStandalone(testit);
}
