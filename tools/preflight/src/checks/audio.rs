//! Sound: which audio API the game uses, and whether the host can play it.

use std::collections::BTreeMap;

use super::{Check, Context, Output, Use, join_and};
use crate::host::package_hint;
use crate::model::Finding;

pub struct Audio;

/// DLL name prefixes of XAudio2 and its helpers.
const XAUDIO: &[&str] = &["xaudio2_", "x3daudio1_", "xapofx1_"];

/// DLLs through which anywin plays sound (winmm, DirectSound, Core Audio): all of them reach the
/// host through libpulse-simple.
const SOUND: &[&str] = &["winmm.dll", "dsound.dll", "mmdevapi.dll", "audioses.dll"];

impl Check for Audio {
    fn id(&self) -> &'static str {
        "audio"
    }

    fn run(&self, cx: &Context, out: &mut Output) {
        // every XAudio2 DLL any module imports or names, with the strongest use
        let mut xaudio: BTreeMap<String, Use> = BTreeMap::new();
        for m in cx.modules {
            let imports = m.pe.iter().flat_map(|pe| pe.imports.iter().map(|i| (i.dll.to_ascii_lowercase(), Use::Import)));
            let refs = m.refs.iter().map(|r| (r.clone(), Use::Text));
            for (dll, u) in imports.chain(refs) {
                if XAUDIO.iter().any(|p| dll.starts_with(p)) {
                    let e = xaudio.entry(dll).or_insert(u);
                    *e = (*e).max(u);
                }
            }
        }
        let unprovided: Vec<String> =
            xaudio.keys().filter(|d| cx.runtime_provides(d) != Some(true) && cx.files.find_in(cx.exe_dir, d).is_none()).cloned().collect();
        if !unprovided.is_empty() {
            for d in &unprovided {
                out.claim(d);
            }
            let imported = unprovided.iter().any(|d| xaudio[d] == Use::Import);
            out.fact("XAudio2");
            out.add(
                Finding::warning("Uses XAudio2, which anywin does not have yet")
                    .body(if imported {
                        "The game imports XAudio2. anywin does not implement it yet: expect no sound, and the game may stop \
                         when it sets up its audio engine."
                    } else {
                        "The game names XAudio2 in its code and may load it for sound. anywin does not implement it yet: \
                         expect no sound, or a stop when the game sets up audio."
                    })
                    .items(unprovided.clone()),
            );
        }

        let plays_sound = !xaudio.is_empty() || SOUND.iter().any(|d| cx.use_of(d, |_| false).is_some());
        if plays_sound && !cx.host.has("libpulse-simple.so.0", cx.machine) {
            let users: Vec<String> = SOUND.iter().filter(|d| cx.use_of(d, |_| false).is_some()).map(|s| s.to_string()).collect();
            out.add(
                Finding::warning("No sound library for this game")
                    .body(format!(
                        "anywin plays sound through PulseAudio (libpulse-simple, which PipeWire also provides). It is not \
                         installed for {} programs, so the game will run silent{}.",
                        cx.machine.bits(),
                        if users.is_empty() { String::new() } else { format!(" (it uses {})", join_and(&users)) }
                    ))
                    .item(format!("libpulse-simple.so.0  ({})", package_hint("libpulse-simple.so.0", cx.machine))),
            );
        }
    }
}
