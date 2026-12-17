// @description Tries to fix Discord Clips game audio on Windows: silent Roblox clips and crackly or poppy clip audio. Logs what it sees to the Sunbird console.
// @version 0.1.1
// @author Cater
// @platform windows-x86_64
// @permissions native

// SHA-256 of clipaudio.dll. Sunbird refuses any other file, so update this if you rebuild it.
const LIB_SHA256 = "543abd7b62f1a99b660efea681322b6d426051e759cf7cc11a355bbf19a2aa79";

const DEFAULT_URL = "https://raw.githubusercontent.com/SuperCater/clip-audio-fix/main/dist/clipaudio.dll";

let lib = null;

const settings = phoenix.settings.define({
  libraryUrl: {
    type: "text",
    title: "clipaudio.dll link",
    description:
      "Where clipaudio.dll is downloaded from. The default is dist/clipaudio.dll in this repo. Reload the plugin after changing it.",
    default: DEFAULT_URL,
  },
  redirectRoblox: {
    type: "switch",
    title: "Point Roblox captures at the game",
    description:
      "When Discord captures a Roblox launcher (Bloxstrap, Fishstrap, RobloxPlayerLauncher...) or a process that already exited, capture RobloxPlayerBeta.exe instead.",
    default: true,
    onChange: () => push(),
  },
  launchers: {
    type: "text",
    title: "Launcher names",
    description: "Comma-separated .exe names to redirect away from.",
    default: "Bloxstrap.exe,Fishstrap.exe,Voidstrap.exe,Froststrap.exe,Lunastrap.exe,RobloxPlayerLauncher.exe",
    onChange: () => push(),
  },
  hqResampler: {
    type: "switch",
    title: "High-quality resampler",
    description:
      "Asks Windows for its better sample-rate converter when the game's output rate differs from the clip's.",
    default: true,
    onChange: () => push(),
  },
  bufferMs: {
    type: "number",
    title: "Minimum capture buffer (ms)",
    description: "A bigger buffer drops fewer samples when Discord reads late. 0 keeps Discord's own. Max 500.",
    default: 100,
    onChange: () => push(),
  },
  verbose: {
    type: "switch",
    title: "Verbose logging",
    default: true,
    onChange: () => push(),
  },
  status: {
    type: "button",
    title: "Show capture status",
    onPress() {
      if (lib === null || !phoenix.native) {
        phoenix.ui.toast("clipaudio.dll isn't loaded, check the Sunbird console");
        return;
      }
      const text = phoenix.native.call(lib, "clip_status") ?? "no reply";
      phoenix.log.info(text);
      phoenix.ui.toast(text);
    },
  },
  howTo: {
    type: "notice",
    title: "After turning this on, restart the game (or toggle Clips off and on) so Discord starts a new capture.",
  },
});

function config() {
  const ms = Math.max(0, Math.min(500, Math.round(Number(settings.bufferMs) || 0)));
  return [
    `redirect=${settings.redirectRoblox ? 1 : 0}`,
    `hq=${settings.hqResampler ? 1 : 0}`,
    `buffer_ms=${ms}`,
    `verbose=${settings.verbose ? 1 : 0}`,
    `launchers=${settings.launchers.replace(/;/g, ",")}`,
  ].join(";");
}

function push() {
  if (lib === null || !phoenix.native) return;
  phoenix.native.call(lib, "clip_config", config());
}

(async () => {
  if (!phoenix.native) {
    phoenix.log.warn("Accept the native library warning for this plugin; it reloads once you do.");
    return;
  }
  try {
    // Anything that isn't a link to a .dll (like the plugin's own link) falls back to the default.
    const url = /^https:\/\/\S+\.dll(\?\S*)?$/i.test(settings.libraryUrl.trim())
      ? settings.libraryUrl.trim()
      : DEFAULT_URL;
    if (url !== settings.libraryUrl.trim()) phoenix.log.warn(`"${settings.libraryUrl}" isn't a .dll link, using ${DEFAULT_URL}`);
    lib = await phoenix.native.load(url, LIB_SHA256);
    push();
    phoenix.log.info("clipaudio.dll loaded; play a game and save a clip, then press Show capture status");
  } catch (err) {
    phoenix.log.error(`Couldn't load clipaudio.dll: ${err}`);
    phoenix.ui.toast("Clip Audio Fix: couldn't load clipaudio.dll, see the Sunbird console");
  }
})();
