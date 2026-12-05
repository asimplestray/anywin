//! Input devices: keyboard and mouse work; game controllers do not yet.

use super::{Check, Context, Output, join_and};
use crate::model::Finding;

pub struct Input;

/// DLLs games read controllers through.
const CONTROLLER_APIS: &[&str] = &["xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll", "xinput1_2.dll", "xinput1_1.dll", "gameinput.dll"];

impl Check for Input {
    fn id(&self) -> &'static str {
        "input"
    }

    fn run(&self, cx: &Context, out: &mut Output) {
        let used: Vec<String> =
            CONTROLLER_APIS.iter().filter(|d| cx.use_of(d, |_| false).is_some()).map(|s| s.to_string()).collect();
        if used.is_empty() {
            return;
        }
        out.add(
            Finding::info("Game controllers are not supported yet")
                .body(format!(
                    "The game can read controllers ({}). anywin answers that none is connected, so play with keyboard and \
                     mouse.",
                    join_and(&used)
                )),
        );
        // a controller DLL the runtime lacks entirely is explained here; one it implements in part
        // stays in the function list, where a missing function still shows
        for d in used.iter().filter(|d| cx.runtime_provides(d) != Some(true)) {
            out.claim(d);
        }
    }
}
