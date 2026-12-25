//! Single-use, synchronous RVZ reader for the web import worker.
//! The worker supplies a random-access local File, never a network URL.
//! Keep decompression in nod, the same reader as the native importer.
use nod::read::{DiscOptions, DiscReader, DiscStream};
use std::{cell::RefCell, io::{self, Read}};

#[derive(Clone)]
struct PickedFile(u32);

unsafe extern "C" {
    fn read_picked_file(offset: u32, dst: *mut u8, length: usize) -> i32;
}

impl DiscStream for PickedFile {
    fn stream_len(&mut self) -> io::Result<u64> { Ok(self.0 as u64) }

    fn read_exact_at(&mut self, buf: &mut [u8], offset: u64) -> io::Result<()> {
        if offset > self.0 as u64 || buf.len() > (self.0 - offset as u32) as usize {
            return Err(io::ErrorKind::UnexpectedEof.into());
        }
        // The callback copies into precisely this live slice before returning.
        if !buf.is_empty() && unsafe {
            read_picked_file(offset as u32, buf.as_mut_ptr(), buf.len())
        } != 1 {
            return Err(io::ErrorKind::UnexpectedEof.into());
        }
        Ok(())
    }
}

thread_local! {
    static READER: RefCell<Option<DiscReader>> = const { RefCell::new(None) };
}

#[unsafe(no_mangle)]
pub extern "C" fn rvz_open(size: u32) -> u32 {
    let stream = Box::new(PickedFile(size));
    let Ok(disc) = DiscReader::new_stream(stream, &DiscOptions::default()) else { return 0 };
    let len = disc.disc_size();
    if !(0x440..=1_459_978_240).contains(&len) { return 0; }
    READER.with(|slot| slot.replace(Some(disc)));
    len as u32
}

/// The JS caller provides a reusable output allocation of at least len bytes.
/// No references into the Wasm heap survive a return to the worker.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rvz_next(ptr: *mut u8, len: usize) -> i32 {
    if ptr.is_null() || len == 0 || len > 2 * 1024 * 1024 { return 0; }
    let chunk = unsafe { std::slice::from_raw_parts_mut(ptr, len) };
    READER.with(|slot| {
        let mut reader = slot.borrow_mut();
        let Some(disc) = reader.as_mut() else { return 0; };
        i32::from(disc.read_exact(chunk).is_ok())
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn rvz_close() {
    READER.with(|slot| slot.replace(None));
}
