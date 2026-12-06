//! Image-read provenance for the post-fixed-point certification pass.
//!
//! The recorder is absent during ordinary analysis. It observes reads (also
//! failed reads), never their values or the decoder's decisions. A scope owns
//! its state and restores the previous recorder on unwind, so neither a cache
//! nor a previous node can supply evidence for the next node.

use std::cell::RefCell;
use std::collections::BTreeSet;
use std::ops::Range;

#[derive(Debug, Clone, Default)]
pub struct Reads {
    pub ranges: Vec<(usize, usize)>,
    pub facts: BTreeSet<(&'static str, u32, u8, u8)>,
    pub bounds: BTreeSet<(&'static str, usize, bool)>,
    pub foreign_image: bool,
}

struct Active {
    base: usize,
    length: usize,
    reads: Reads,
}

thread_local! {
    static ACTIVE: RefCell<Option<Active>> = const { RefCell::new(None) };
}

pub struct Recording {
    previous: Option<Active>,
    finished: bool,
}

impl Recording {
    pub fn new(image: &[u8]) -> Self {
        let next = Active {
            base: image.as_ptr() as usize,
            length: image.len(),
            reads: Reads::default(),
        };
        let previous = ACTIVE.with(|slot| slot.replace(Some(next)));
        Self {
            previous,
            finished: false,
        }
    }

    pub fn finish(mut self) -> Reads {
        let mut reads = ACTIVE
            .with(|slot| slot.replace(self.previous.take()))
            .expect("active source recorder")
            .reads;
        self.finished = true;
        reads.ranges.sort_unstable();
        let mut merged: Vec<(usize, usize)> = Vec::new();
        for (offset, length) in reads.ranges {
            let end = offset.saturating_add(length);
            if let Some(last) = merged.last_mut() {
                if offset <= last.0.saturating_add(last.1) {
                    last.1 = end.max(last.0.saturating_add(last.1)) - last.0;
                    continue;
                }
            }
            merged.push((offset, length));
        }
        reads.ranges = merged;
        reads
    }
}

impl Drop for Recording {
    fn drop(&mut self) {
        if !self.finished {
            ACTIVE.with(|slot| {
                slot.replace(self.previous.take());
            });
        }
    }
}

fn record(image: &[u8], range: Range<usize>) {
    ACTIVE.with(|slot| {
        let mut active = slot.borrow_mut();
        let Some(active) = active.as_mut() else {
            return;
        };
        let address = image.as_ptr() as usize;
        if address < active.base
            || address.saturating_add(image.len()) > active.base.saturating_add(active.length)
        {
            active.reads.foreign_image = true;
            return;
        }
        if range.end > range.start {
            active
                .reads
                .ranges
                .push((address - active.base + range.start, range.end - range.start));
        }
    });
}

pub fn request(image: &[u8], range: Range<usize>) {
    record(image, range);
}

pub fn fact(kind: &'static str, pc: u32, m: u8, x: u8) {
    ACTIVE.with(|slot| {
        if let Some(active) = slot.borrow_mut().as_mut() {
            active
                .reads
                .facts
                .insert((kind, pc & 0xFFFFFF, m & 1, x & 1));
        }
    });
}

pub fn facts() -> BTreeSet<(&'static str, u32, u8, u8)> {
    ACTIVE.with(|slot| {
        slot.borrow()
            .as_ref()
            .map(|a| a.reads.facts.clone())
            .unwrap_or_default()
    })
}

pub fn byte(image: &[u8], offset: usize) -> u8 {
    record(image, offset..offset.saturating_add(1));
    image[offset]
}

pub fn get_byte(image: &[u8], offset: usize) -> Option<&u8> {
    record(image, offset..offset.saturating_add(1));
    image.get(offset)
}

pub fn slice(image: &[u8], range: Range<usize>) -> &[u8] {
    record(image, range.clone());
    &image[range]
}

pub fn get_slice(image: &[u8], range: Range<usize>) -> Option<&[u8]> {
    record(image, range.clone());
    image.get(range)
}

/// A failed bounds check is a negative image fact too. Recording its last
/// requested byte preserves that fact when a later mod grows the image.
pub fn available(image: &[u8], end: usize) -> bool {
    bound("buffer", image.len(), end);
    end <= image.len()
}

pub fn bound(kind: &'static str, length: usize, end: usize) {
    ACTIVE.with(|slot| {
        if let Some(active) = slot.borrow_mut().as_mut() {
            active.reads.bounds.insert((kind, end, end <= length));
        }
    });
}

pub fn original_available(length: usize, end: usize) -> bool {
    bound("image", length, end);
    end <= length
}
