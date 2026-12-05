// Alt+T (CmdTranslateSelectionNow) translates the selection: the Translate dialog
// opens and translation starts without a push on the Translate button. The menu
// command CmdTranslateSelection still waits for the button. Uses the Custom AI engine with
// a fake OpenAI-compatible server, so no external service is needed.
//
// orig only: ng does not have the shortcut yet.
// Run: bun tests/selection-translate-shortcut.ts [--no-build]

import { join } from "node:path";
import { cmdId, ROOT, runStandalone, USE_NG, writeAppdata } from "./util.ts";
import { killAndWait, launchControlled, sendCommand } from "./win-automation.ts";
import {
  enumChildWindows,
  enumWindows,
  getControlText,
  getWindowPid,
  getWindowText,
  isWindowVisible,
  postKeyWithModifier,
  sleep,
} from "./winapi.ts";

const VK_MENU = 0x12;
const VK_T = 0x54;

function findDialog(pid: number, frame: number): number {
  let found = 0;
  enumWindows((h) => {
    if (h !== frame && getWindowPid(h) === pid && isWindowVisible(h) && getWindowText(h) === "Translate") {
      found = h;
      return false;
    }
    return true;
  });
  return found;
}

function dialogContains(dlg: number, text: string): boolean {
  let found = false;
  enumChildWindows(dlg, (h) => {
    found = getControlText(h).includes(text);
    return !found;
  });
  return found;
}

async function pressAltT(frame: number): Promise<void> {
  const release = postKeyWithModifier(frame, VK_T, VK_MENU);
  await sleep(300);
  release();
}

async function waitFor(what: string, cond: () => boolean, ms = 8000): Promise<void> {
  const deadline = Date.now() + ms;
  while (Date.now() < deadline) {
    if (cond()) return;
    await sleep(100);
  }
  throw new Error(`selection-translate-shortcut: ${what}`);
}

async function runApp(
  settings: string,
  env: Record<string, string>,
  body: (pid: number, frame: number, client: any) => Promise<void>,
) {
  const pdf = join(ROOT, "ext", "a-zlib", "zlib.3.pdf");
  const appdata = writeAppdata("selection-translate-shortcut", settings);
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
    console.log("SKIP selection-translate-shortcut: orig only");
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
  const settings =
    `TranslateToLang = Korean\nTranslateEngine = Custom AI\n` +
    `CustomAI [\n BaseURL = http://127.0.0.1:${port}/v1\n ApiKeyEnv = SUMATRA_CUSTOM_AI_TEST_KEY\n Model = fixture-model\n]\n`;

  try {
    await runApp(settings, env, async (pid, frame, client) => {
      // no selection: Alt+T does nothing
      await pressAltT(frame);
      await sleep(1000);
      if (findDialog(pid, frame)) throw new Error("selection-translate-shortcut: dialog opened without a selection");

      await client.seedTextSelection(1);
      // a posted key is sometimes dropped on this machine: press again until the dialog opens
      let dlg = 0;
      for (let attempt = 0; attempt < 3 && !dlg; attempt++) {
        await pressAltT(frame);
        await waitFor("", () => (dlg = findDialog(pid, frame)) !== 0, 3000).catch(() => {});
      }
      if (!dlg) throw new Error("selection-translate-shortcut: Alt+T did not open the Translate dialog");
      await waitFor("the dialog did not show the translation", () => dialogContains(dlg, "你好 world"), 15000);

      const sent = message();
      worker.postMessage("lastPrompt");
      const prompt = (await sent).lastPrompt ?? "";
      if (!prompt.includes("Korean")) throw new Error(`prompt lacks the target language: ${prompt}`);
    });

    // the menu / toolbar command opens the dialog but waits for the Translate button
    await runApp(settings, env, async (pid, frame, client) => {
      await client.seedTextSelection(1);
      sendCommand(frame, cmdId("CmdTranslateSelection"));
      let dlg = 0;
      await waitFor(
        "CmdTranslateSelection did not open the Translate dialog",
        () => (dlg = findDialog(pid, frame)) !== 0,
      );
      await sleep(2000);
      if (dialogContains(dlg, "你好 world")) {
        throw new Error("selection-translate-shortcut: CmdTranslateSelection started the translation");
      }
    });

    // custom shortcuts win over built-in ones: binding Alt+T to another command takes it from translation
    const remapped = `Shortcuts [\n [\n  Cmd = CmdToggleBookmarks\n  Key = Alt+T\n ]\n]\n${settings}`;
    await runApp(remapped, env, async (pid, frame, client) => {
      await client.seedTextSelection(1);
      await pressAltT(frame);
      await sleep(1500);
      if (findDialog(pid, frame)) throw new Error("selection-translate-shortcut: Alt+T still works after a remap");
    });
  } finally {
    worker.postMessage("stop");
    await message();
    worker.terminate();
  }
  console.log("selection-translate-shortcut: OK");
}

if (import.meta.main) {
  await runStandalone(testit);
}
