//! What the chrome shows while things happen: the load progress bar, the
//! mark a tap leaves on the page, and a spinner's angle. Pure (times in
//! milliseconds, no drawing), so the host tests below run it.

/// How long a frame of an animation lasts (about 30 frames a second: the
/// toolbar strip is all that is redrawn for it).
pub const FRAME_MS: u64 = 33;

/// A load the user asked for that Ladybird has not reported starting within
/// this long (Back with no history, a reload of nothing) is dropped.
const UNCONFIRMED_MS: u64 = 1_500;
/// The bar at 100 % after the load finished, then fading out over FADE_MS.
const HOLD_MS: u64 = 180;
const FADE_MS: u64 = 220;
/// Where the bar stands the moment a load starts, and once the page first
/// paints during it.
const START: f32 = 0.08;
const PAINTED: f32 = 0.45;
/// The bar never claims more than this before the load finishes; it eases
/// toward it with this time constant (most pages take seconds here).
const CEILING: f32 = 0.9;
const EASE_MS: f32 = 4_000.0;

/// The progress bar's state. Ladybird reports when a load starts and
/// finishes, not how far along it is, so the bar eases toward CEILING and
/// completes when the load does: a page that takes long still visibly moves.
#[derive(Default, Clone, Copy, Debug, PartialEq)]
pub struct Progress {
    /// When the load started, and whether Ladybird has said so (false: the
    /// user asked for it and it has not been confirmed yet).
    started: Option<(u64, bool)>,
    /// The bar's floor: raised when the page paints during the load.
    floor: f32,
    /// When the load finished (the bar completes and fades from then).
    finished: Option<u64>,
}

impl Progress {
    /// The user asked for a load (Go, Back, Reload): show the bar now,
    /// before Ladybird says the load started.
    pub fn requested(&mut self, now: u64) {
        if !self.loading() {
            *self = Progress { started: Some((now, false)), floor: START, finished: None };
        }
    }
    /// Ladybird says a load started (or one the user asked for has).
    pub fn started(&mut self, now: u64) {
        match self.started {
            Some((at, false)) if self.finished.is_none() => self.started = Some((at, true)),
            Some((_, true)) if self.finished.is_none() => {}
            _ => *self = Progress { started: Some((now, true)), floor: START, finished: None },
        }
    }
    /// The page painted while it loads: it is well under way.
    pub fn painted(&mut self, now: u64) {
        if self.loading() {
            self.floor = self.floor.max(PAINTED).max(self.eased(now));
        }
    }
    /// Ladybird says the load finished (or the user stopped it).
    pub fn finished(&mut self, now: u64) {
        if self.started.is_some() && self.finished.is_none() {
            self.finished = Some(now);
        }
    }
    pub fn loading(&self) -> bool {
        self.started.is_some() && self.finished.is_none()
    }

    fn eased(&self, now: u64) -> f32 {
        let Some((at, _)) = self.started else { return 0.0 };
        let t = now.saturating_sub(at) as f32;
        let k = 1.0 - (-t / EASE_MS).exp();
        self.floor + (CEILING - self.floor).max(0.0) * k
    }

    /// The bar to draw at `now`: how far across (0 to 1) and how opaque, or
    /// None when there is no bar. Also drops a request Ladybird never took up.
    pub fn bar(&mut self, now: u64) -> Option<(f32, f32)> {
        if let Some((at, false)) = self.started {
            if self.finished.is_none() && now.saturating_sub(at) > UNCONFIRMED_MS {
                *self = Progress::default();
            }
        }
        self.started?;
        match self.finished {
            None => Some((self.eased(now).min(CEILING), 1.0)),
            Some(at) => {
                let t = now.saturating_sub(at);
                if t < HOLD_MS {
                    Some((1.0, 1.0))
                } else if t < HOLD_MS + FADE_MS {
                    Some((1.0, 1.0 - (t - HOLD_MS) as f32 / FADE_MS as f32))
                } else {
                    *self = Progress::default();
                    None
                }
            }
        }
    }

    /// Whether the bar still changes over time (the loop redraws it).
    pub fn animating(&self) -> bool {
        self.started.is_some()
    }
}

/// How long a tap's mark stays on the page.
pub const MARK_MS: u64 = 320;

/// The mark a touch on the page leaves, so a tap is seen to land even when
/// the page takes a while to answer it.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Mark {
    pub x: i32,
    pub y: i32,
    at: u64,
    /// Still held: the mark stays full until the finger lifts.
    held: bool,
}

impl Mark {
    pub fn down(x: i32, y: i32, now: u64) -> Mark {
        Mark { x, y, at: now, held: true }
    }
    /// The finger lifted: the mark fades from now.
    pub fn up(&mut self, now: u64) {
        if self.held {
            self.held = false;
            self.at = now;
        }
    }
    /// Radius and opacity at `now`; None once it has faded.
    pub fn look(&self, now: u64) -> Option<(f32, f32)> {
        const R0: f32 = 26.0;
        const R1: f32 = 64.0;
        const PEAK: f32 = 0.22;
        if self.held {
            // Grows a little while held, to its full size in a tenth of a second.
            let t = (now.saturating_sub(self.at) as f32 / 100.0).min(1.0);
            return Some((R0 + 8.0 * t, PEAK));
        }
        let t = now.saturating_sub(self.at);
        if t >= MARK_MS {
            return None;
        }
        let f = t as f32 / MARK_MS as f32;
        Some((R0 + 8.0 + (R1 - R0 - 8.0) * f, PEAK * (1.0 - f)))
    }
}

/// A spinner's leading angle (radians) at `now`: one turn a second.
pub fn spin(now: u64) -> f32 {
    (now % 1000) as f32 / 1000.0 * std::f32::consts::TAU - std::f32::consts::PI
}

/// The toolbar buttons that act when released over them.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Button {
    Home,
    Back,
    Reload,
    Keys,
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_bar_shows_at_once_eases_and_completes_then_goes() {
        let mut p = Progress::default();
        assert_eq!(p.bar(0), None, "no load, no bar");
        p.requested(1_000);
        let (f0, a0) = p.bar(1_000).unwrap();
        assert!((f0 - START).abs() < 1e-3 && a0 == 1.0, "shown the moment it is asked for");
        p.started(1_100);
        let mut last = f0;
        for t in (1_100..20_000).step_by(500) {
            let (f, _) = p.bar(t).unwrap();
            assert!(f >= last && f <= CEILING, "it only moves forward and never claims done: {f} at {t}");
            last = f;
        }
        assert!(last > 0.85, "a long load gets near the ceiling: {last}");
        p.finished(20_000);
        assert_eq!(p.bar(20_000), Some((1.0, 1.0)), "completes when the load does");
        let (_, a) = p.bar(20_000 + HOLD_MS + FADE_MS / 2).unwrap();
        assert!(a > 0.3 && a < 0.7, "then fades: {a}");
        assert_eq!(p.bar(20_000 + HOLD_MS + FADE_MS + 1), None, "and goes");
        assert!(!p.animating());
    }

    #[test]
    fn a_first_paint_jumps_the_bar_forward() {
        let mut p = Progress::default();
        p.started(0);
        let before = p.bar(200).unwrap().0;
        p.painted(200);
        let after = p.bar(200).unwrap().0;
        assert!(after >= PAINTED && after > before, "{before} -> {after}");
        // Painting again never moves it back.
        p.painted(5_000);
        assert!(p.bar(5_000).unwrap().0 >= after);
    }

    #[test]
    fn a_request_ladybird_never_takes_up_goes_away() {
        let mut p = Progress::default();
        p.requested(0);
        assert!(p.bar(UNCONFIRMED_MS).is_some());
        assert_eq!(p.bar(UNCONFIRMED_MS + 1), None, "Back with no history: no bar left spinning");
        // Confirmed in time, it stays however long the load takes.
        let mut p = Progress::default();
        p.requested(0);
        p.started(900);
        assert!(p.bar(30_000).is_some());
    }

    #[test]
    fn a_new_load_while_one_finishes_starts_over() {
        let mut p = Progress::default();
        p.started(0);
        p.finished(5_000);
        p.started(5_050);
        assert!(p.loading());
        let (f, a) = p.bar(5_050).unwrap();
        assert!((f - START).abs() < 1e-3 && a == 1.0, "{f} {a}");
    }

    #[test]
    fn a_mark_holds_while_touched_and_fades_after() {
        let mut m = Mark::down(100, 400, 0);
        let (r0, a0) = m.look(0).unwrap();
        let (r1, a1) = m.look(5_000).unwrap();
        assert!(r1 > r0 && a0 == a1, "held: grows a little, stays visible");
        m.up(5_000);
        let (r2, a2) = m.look(5_000 + MARK_MS / 2).unwrap();
        assert!(r2 > r1 && a2 < a1, "released: spreads and fades");
        assert_eq!(m.look(5_000 + MARK_MS), None);
    }

    #[test]
    fn the_spinner_turns_once_a_second() {
        assert!((spin(0) + std::f32::consts::PI).abs() < 1e-5);
        assert!((spin(500)).abs() < 1e-5);
        assert_eq!(spin(250), spin(1_250));
    }
}
