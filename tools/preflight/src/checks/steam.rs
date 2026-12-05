//! Steam: whether the game uses the Steam API, and whether `--steam` applies.

use super::{Check, Context, Output};
use crate::model::Finding;
use crate::pe::Machine;

pub struct Steam;

impl Check for Steam {
    fn id(&self) -> &'static str {
        "steam"
    }

    fn run(&self, cx: &Context, out: &mut Output) {
        let api = if cx.machine == Machine::X86 { "steam_api.dll" } else { "steam_api64.dll" };
        // named by a module, or by another file of the folder (a managed assembly calls it by name)
        let uses_api = cx.module(api).is_some() || !cx.named_by(api).is_empty();

        // SteamStub: Steam's DRM wrapper adds a ".bind" section that decrypts the game at start
        if cx.exe.has_section(".bind") {
            out.add(Finding::warning("Wrapped by Steam's DRM").body(
                "The exe has a .bind section, the mark of Steam's DRM wrapper (SteamStub), which unpacks the game when it \
                 starts and checks that Steam is running. anywin has not been tested with it.",
            ));
        }
        if !uses_api {
            return;
        }
        out.fact("Steam");
        if cx.machine == Machine::X86 {
            out.add(Finding::info("Uses Steam (32-bit)").body(
                "--steam, which connects a game to the Steam client, is available for 64-bit games only. This game will be \
                 told that Steam is not running: games that need Steam for achievements or online features lose them, and \
                 some refuse to start.",
            ));
            return;
        }
        let bridge = cx.anywin.is_none_or(|a| a.steam_bridge.is_some());
        let mut f = Finding::action("Relink with --steam").body(
            "The game talks to Steam through steam_api64.dll. With --steam it reaches your running Steam client; without \
             it the game is told Steam is not running, and most Steam games then close or ask you to start Steam. Keep \
             Steam running when you play. --steam makes the program load Steam's steamclient.so, so it is not a fully \
             static file.",
        );
        if bridge {
            f = f.option(&["--steam"]);
        } else {
            f = f
                .item("libanywin_steam.o is missing next to the relinker")
                .step("In the anywin folder, run make: it builds the Steam bridge (libanywin_steam.o)");
        }
        out.add(f);
        if cx.host.steamclient.is_none() {
            out.add(Finding::warning("Steam client not found").body(
                "steamclient.so was not found in ~/.steam/sdk64, ~/.local/share/Steam/linux64 or ~/.steam/steam/linux64. \
                 Install Steam and log in once, or set ANYWIN_STEAMCLIENT to its path.",
            ));
        }
    }
}
