// SPDX-License-Identifier: GPL-3.0-only
//! Receive side only: the owner of one link gets one reader and one pair of sinks.
//! No discovery, connection, TX, retry, or device reset.
use crate::{obdx_decode, obdx_frame_size, Decoded};
use obd_session_rs::transport::byte::{ByteSink, LinkDropSink};
use std::mem::MaybeUninit;
use std::sync::{Arc, Condvar, Mutex};
use std::time::Instant;

const CAPACITY: usize = 2 * (super::MAX_DATA + 4);

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RxError { Disconnected, Overflow, Timeout, InvalidFrame }

#[derive(Default)]
struct Buffer { bytes: Vec<u8>, error: Option<RxError> }
impl Buffer {
    fn stop(&mut self, why: RxError) -> RxError {
        self.bytes.clear();
        *self.error.get_or_insert(why)
    }
}

type Shared = (Mutex<Buffer>, Condvar);
pub struct Reader(Arc<Shared>);

impl Reader {
    pub fn channel() -> (Self, ByteSink, LinkDropSink) {
        let shared = Arc::new(Shared::default());
        // Late callbacks from an old peripheral cannot keep the reader alive or feed a new link.
        let rx = Arc::downgrade(&shared);
        let drop_sink = rx.clone();
        let on_bytes: ByteSink = Arc::new(move |bytes| {
            let Some(shared) = rx.upgrade() else { return };
            let mut buf = shared.0.lock().unwrap();
            if buf.error.is_some() || bytes.is_empty() { return; }
            if bytes.len() > CAPACITY - buf.bytes.len() { buf.stop(RxError::Overflow); }
            else { buf.bytes.extend_from_slice(bytes); }
            shared.1.notify_one();
        });
        let on_drop: LinkDropSink = Arc::new(move |_| {
            if let Some(shared) = drop_sink.upgrade() {
                shared.0.lock().unwrap().stop(RxError::Disconnected);
                shared.1.notify_one();
            }
        });
        (Self(shared), on_bytes, on_drop)
    }

    #[cfg(target_os = "macos")]
    pub(crate) fn idle(&self) -> bool {
        let buf = self.0.0.lock().unwrap();
        buf.error.is_none() && buf.bytes.is_empty()
    }

    // The native adapter decodes these chunks itself, including coalesced ACK + RX.
    #[cfg(target_os = "macos")]
    pub(crate) fn take_bytes(&mut self, deadline: Instant, out: &mut [u8]) -> Result<usize, RxError> {
        let mut buf = self.0.0.lock().unwrap();
        loop {
            if let Some(e) = buf.error { return Err(e); }
            let now = Instant::now();
            if now >= deadline { return Err(buf.stop(RxError::Timeout)); }
            if !buf.bytes.is_empty() {
                let n = buf.bytes.len().min(out.len());
                out[..n].copy_from_slice(&buf.bytes[..n]);
                buf.bytes.drain(..n);
                return Ok(n);
            }
            (buf, _) = self.0.1.wait_timeout(buf, deadline - now).unwrap();
        }
    }

    /// Returns exactly one validated envelope. Failure invalidates this link, including buffered data.
    pub fn receive_until(&mut self, deadline: Instant) -> Result<Decoded, RxError> {
        let mut buf = self.0.0.lock().unwrap();
        loop {
            if let Some(e) = buf.error { return Err(e); }
            let now = Instant::now();
            if now >= deadline { return Err(buf.stop(RxError::Timeout)); }
            // The existing C ABI is strict about headers and checksums. Never resync over bad data.
            let size = unsafe { obdx_frame_size(buf.bytes.as_ptr(), buf.bytes.len().min(3)) };
            if size < 0 { return Err(buf.stop(RxError::InvalidFrame)); }
            if size > 0 && size as usize <= buf.bytes.len() {
                let mut out = MaybeUninit::uninit();
                // obdx_decode initializes the entire output on success; the input is locked here.
                if unsafe { obdx_decode(buf.bytes.as_ptr(), size as usize, out.as_mut_ptr()) } != 0 {
                    return Err(buf.stop(RxError::InvalidFrame));
                }
                buf.bytes.drain(..size as usize);
                if Instant::now() >= deadline { return Err(buf.stop(RxError::Timeout)); }
                return Ok(unsafe { out.assume_init() });
            }
            (buf, _) = self.0.1.wait_timeout(buf, deadline - now).unwrap();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::Duration;
    fn deadline() -> Instant { Instant::now() + Duration::from_secs(2) }
    fn ack() -> [u8; 4] { [0x20, 1, 0, 0xde] }

    #[test]
    fn fragmented_and_coalesced_callbacks_preserve_image_sized_stream() {
        let (mut reader, feed, _drop) = Reader::channel();
        for page in 0..2048u32 {
            let payload: Vec<_> = (0..1024u32).map(|i| ((page * 17 + (page >> 8) + i) & 255) as u8).collect();
            // Legacy large RX fixture: CAN ID, response service, then one 1 KiB page.
            let mut packet = vec![9, 4, 5, 0, 0, 7, 0xe8, 0x63];
            packet.extend(&payload);
            packet.push(packet.iter().fold(0xffu8, |sum, b| sum.wrapping_sub(*b)));
            packet.extend(ack());
            for chunk in packet.chunks(20) { feed(chunk); }
            let frame = reader.receive_until(deadline()).unwrap();
            assert_eq!((frame.kind, frame.id, frame.length, frame.data[0]), (1, 0x7e8, 1025, 0x63));
            assert_eq!(&frame.data[1..1025], &payload);
            assert_eq!(reader.receive_until(deadline()).unwrap().command, 0x20);
        }
    }

    #[test]
    fn disconnect_wakes_reader_and_discards_partial_data() {
        let (mut reader, feed, disconnect) = Reader::channel();
        feed(&[9, 4, 5]);
        let worker = std::thread::spawn(move || reader.receive_until(deadline()).err());
        disconnect(String::new());
        feed(&ack());
        assert_eq!(worker.join().unwrap(), Some(RxError::Disconnected));
    }

    #[test]
    fn timeout_is_terminal_even_if_the_rest_arrives() {
        let (mut reader, feed, _drop) = Reader::channel();
        feed(&ack()[..2]);
        assert_eq!(reader.receive_until(Instant::now() + Duration::from_millis(5)).err(), Some(RxError::Timeout));
        feed(&ack()[2..]);
        assert_eq!(reader.receive_until(deadline()).err(), Some(RxError::Timeout));
    }

    #[test]
    fn bad_checksum_and_overflow_are_terminal() {
        for (chunk, error) in [(vec![0x20, 1, 0, 0xff], RxError::InvalidFrame),
                               (vec![8; CAPACITY + 1], RxError::Overflow)] {
            let (mut reader, feed, _drop) = Reader::channel();
            feed(&chunk); feed(&ack());
            assert_eq!(reader.receive_until(deadline()).err(), Some(error));
        }
    }
}
