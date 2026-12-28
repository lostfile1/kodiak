//! The sounds a new server starts with.
//!
//! They are worked out here from sine, square, triangle and saw waves and a
//! little noise, so there are no audio files to ship and nothing borrowed
//! from anyone. Each is 16 kHz mono, as the protocol wants, and short.

const RATE: f32 = 16000.0;

#[derive(Clone, Copy)]
enum Wave {
    Sine,
    Square,
    Triangle,
    Saw,
    Noise,
}

struct Track {
    s: Vec<f32>,
    seed: u32,
}

impl Track {
    fn new(seconds: f32) -> Track {
        Track { s: vec![0.0; (seconds * RATE) as usize], seed: 0x2545_f491 }
    }

    fn noise(&mut self) -> f32 {
        // xorshift: the same "random" every time, so the sounds never change
        self.seed ^= self.seed << 13;
        self.seed ^= self.seed >> 17;
        self.seed ^= self.seed << 5;
        (self.seed as f32 / u32::MAX as f32) * 2.0 - 1.0
    }

    /// One note mixed in at `at` seconds: it glides from `f0` to `f1`, fades
    /// in over a few milliseconds (no click) and dies away at `decay`
    /// (bigger is quicker; 0 holds it level until a short release).
    #[allow(clippy::too_many_arguments)]
    fn note(&mut self, wave: Wave, at: f32, len: f32, f0: f32, f1: f32, vol: f32, decay: f32) {
        let start = (at * RATE) as usize;
        let n = (len * RATE) as usize;
        let attack = 0.004 * RATE;
        let release = (0.012 * RATE).min(n as f32 / 2.0);
        let mut phase = 0.0f32;
        let mut low = 0.0f32;
        for i in 0..n {
            let Some(_) = self.s.get(start + i) else { break };
            let t = i as f32 / n as f32;
            let f = f0 + (f1 - f0) * t;
            phase = (phase + f / RATE).fract();
            let v = match wave {
                Wave::Sine => (phase * std::f32::consts::TAU).sin(),
                Wave::Square => if phase < 0.5 { 0.7 } else { -0.7 },
                Wave::Triangle => 4.0 * (phase - 0.5).abs() - 1.0,
                Wave::Saw => (2.0 * phase - 1.0) * 0.8,
                Wave::Noise => {
                    // "f" is how bright the noise is: a one-pole low-pass
                    let k = (f / RATE * std::f32::consts::TAU).min(1.0);
                    let x = self.noise();
                    low += k * (x - low);
                    low * 2.5
                }
            };
            let mut env = (i as f32 / attack).min(1.0) * ((n - i) as f32 / release).min(1.0);
            env *= (-decay * i as f32 / RATE).exp();
            self.s[start + i] += v * vol * env;
        }
    }

    fn pcm(self) -> Vec<u8> {
        let mut out = Vec::with_capacity(self.s.len() * 2);
        for v in self.s {
            out.extend_from_slice(&((v.clamp(-1.0, 1.0) * 32767.0) as i16).to_le_bytes());
        }
        out
    }
}

/// Note names to hertz, near enough.
const C4: f32 = 261.6;
const G4: f32 = 392.0;
const C5: f32 = 523.3;
const E5: f32 = 659.3;
const G5: f32 = 784.0;
const B5: f32 = 987.8;
const C6: f32 = 1046.5;
const E6: f32 = 1318.5;

/// (name, 16 kHz mono signed 16-bit little-endian samples)
pub fn defaults() -> Vec<(&'static str, Vec<u8>)> {
    use Wave::*;
    let mut all = Vec::new();
    let mut add = |name: &'static str, t: Track| all.push((name, t.pcm()));

    // ---- played by clients on their own when things happen: kept quiet

    // a private message: two soft notes going up
    let mut t = Track::new(0.24);
    t.note(Sine, 0.0, 0.09, G5, G5, 0.22, 8.0);
    t.note(Sine, 0.09, 0.15, C6, C6, 0.22, 14.0);
    add("message", t);

    // your name came up in chat: three quick notes
    let mut t = Track::new(0.36);
    t.note(Triangle, 0.0, 0.07, E5, E5, 0.25, 6.0);
    t.note(Triangle, 0.08, 0.07, G5, G5, 0.25, 6.0);
    t.note(Triangle, 0.16, 0.20, E6, E6, 0.25, 12.0);
    add("mention", t);

    // someone arrived: up
    let mut t = Track::new(0.30);
    t.note(Sine, 0.0, 0.11, C5, C5, 0.20, 8.0);
    t.note(Sine, 0.11, 0.19, G5, G5, 0.20, 12.0);
    add("join", t);

    // someone went: down
    let mut t = Track::new(0.30);
    t.note(Sine, 0.0, 0.11, G5, G5, 0.20, 8.0);
    t.note(Sine, 0.11, 0.19, C5, C5, 0.20, 12.0);
    add("leave", t);

    // a new post on the news board: the same note twice
    let mut t = Track::new(0.34);
    t.note(Triangle, 0.0, 0.08, E5, E5, 0.24, 10.0);
    t.note(Triangle, 0.14, 0.20, E5, E5, 0.24, 10.0);
    add("news", t);

    // a server announcement: a small fanfare
    let mut t = Track::new(0.75);
    t.note(Square, 0.0, 0.10, C5, C5, 0.16, 4.0);
    t.note(Square, 0.11, 0.10, E5, E5, 0.16, 4.0);
    t.note(Square, 0.22, 0.10, G5, G5, 0.16, 4.0);
    t.note(Square, 0.33, 0.42, C6, C6, 0.16, 5.0);
    t.note(Triangle, 0.33, 0.42, G5, G5, 0.14, 5.0);
    add("announce", t);

    // ---- for "/sound name"

    let mut t = Track::new(0.16);
    t.note(Square, 0.0, 0.16, 1000.0, 1000.0, 0.22, 0.0);
    add("beep", t);

    // a small bell: a note and an out-of-tune overtone ringing off
    let mut t = Track::new(0.9);
    t.note(Sine, 0.0, 0.9, 1568.0, 1568.0, 0.30, 5.0);
    t.note(Sine, 0.0, 0.9, 1568.0 * 2.76, 1568.0 * 2.76, 0.12, 9.0);
    t.note(Sine, 0.0, 0.9, 784.0, 784.0, 0.08, 4.0);
    add("ding", t);

    // ta-da: a run up and a held chord
    let mut t = Track::new(1.1);
    t.note(Square, 0.0, 0.09, C5, C5, 0.15, 3.0);
    t.note(Square, 0.10, 0.09, E5, E5, 0.15, 3.0);
    t.note(Square, 0.20, 0.09, G5, G5, 0.15, 3.0);
    for f in [C5, E5, G5, C6] {
        t.note(Triangle, 0.32, 0.78, f, f, 0.13, 3.0);
    }
    add("tada", t);

    // wrong answer
    let mut t = Track::new(0.55);
    t.note(Saw, 0.0, 0.55, 110.0, 110.0, 0.26, 0.0);
    t.note(Saw, 0.0, 0.55, 116.0, 116.0, 0.20, 0.0);
    add("buzzer", t);

    let mut t = Track::new(0.45);
    t.note(Square, 0.0, 0.07, B5, B5, 0.18, 0.0);
    t.note(Square, 0.07, 0.38, E6, E6, 0.18, 7.0);
    add("coin", t);

    // a run of notes climbing two octaves
    let mut t = Track::new(0.55);
    for (i, f) in [C4, G4, C5, E5, G5, C6, E6].iter().enumerate() {
        t.note(Square, i as f32 * 0.07, 0.07, *f, *f * 1.03, 0.16, 0.0);
    }
    t.note(Square, 0.49, 0.06, 1568.0, 1568.0, 0.16, 0.0);
    add("powerup", t);

    let mut t = Track::new(0.28);
    t.note(Saw, 0.0, 0.28, 2400.0, 180.0, 0.24, 6.0);
    add("laser", t);

    // noise that starts bright and goes dull, over a falling thump
    let mut t = Track::new(0.9);
    t.note(Noise, 0.0, 0.9, 3000.0, 150.0, 0.24, 4.5);
    t.note(Sine, 0.0, 0.5, 120.0, 40.0, 0.30, 6.0);
    add("explosion", t);

    // noise swelling and passing by
    let mut t = Track::new(0.6);
    t.note(Noise, 0.0, 0.30, 300.0, 2600.0, 0.03, -6.0);
    t.note(Noise, 0.30, 0.30, 2600.0, 400.0, 0.18, 12.0);
    add("whoosh", t);

    // the sad trombone: three falling notes and a long droop
    let mut t = Track::new(1.6);
    for (i, f) in [293.7, 277.2, 261.6].iter().enumerate() {
        t.note(Saw, i as f32 * 0.30, 0.27, *f, *f * 0.97, 0.20, 1.0);
    }
    t.note(Saw, 0.90, 0.70, 246.9, 220.0, 0.20, 1.5);
    add("sad", t);

    // ba-dum tss
    let mut t = Track::new(0.95);
    t.note(Sine, 0.0, 0.14, 180.0, 90.0, 0.45, 18.0);
    t.note(Sine, 0.17, 0.14, 150.0, 75.0, 0.45, 18.0);
    t.note(Noise, 0.36, 0.59, 7000.0, 5000.0, 0.22, 6.0);
    add("rimshot", t);

    // knock, knock
    let mut t = Track::new(0.42);
    for at in [0.0, 0.20] {
        t.note(Sine, at, 0.12, 220.0, 110.0, 0.45, 30.0);
        t.note(Noise, at, 0.03, 1500.0, 800.0, 0.25, 60.0);
    }
    add("knock", t);

    // two tones taking turns
    let mut t = Track::new(0.96);
    for i in 0..6 {
        let f = if i % 2 == 0 { 960.0 } else { 770.0 };
        t.note(Square, i as f32 * 0.16, 0.16, f, f, 0.18, 0.0);
    }
    add("alarm", t);

    all
}
