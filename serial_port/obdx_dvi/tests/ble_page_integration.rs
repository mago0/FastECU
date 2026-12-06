// SPDX-License-Identifier: GPL-3.0-only
// Compiled against the actual C++ reader and Rust library by run_tests.py. No OS BLE calls.
use fastecu_obdx_codec::{ble_pages::{read_image, Failure, GattTx, WriteFuture}, ble_rx::{Reader, RxError}};
use std::{cell::Cell, rc::Rc};

enum Mode { Full, Stall, Lost, Silence }
struct Peer<F,D> { feed: F, drop_link: D, writes: Rc<Cell<usize>>, mode: Mode }
fn checksum(b: &[u8]) -> u8 { b.iter().fold(255u8, |s,b| s.wrapping_sub(*b)) }
fn value(addr: usize) -> u8 { (addr ^ (addr >> 8) ^ (addr >> 16)) as u8 }
impl<F: Fn(&[u8]), D: Fn()> GattTx for Peer<F,D> {
    fn write<'a>(&'a mut self, packet: &'a [u8]) -> WriteFuture<'a> {
        Box::pin(async move {
            let i = self.writes.get(); self.writes.set(i+1);
            assert_eq!(checksum(&packet[..packet.len()-1]),packet[packet.len()-1]);
            if i < 6 {
                let (cmd,sub,val) = [(0x31,1,2),(0x34,0x15,6),(0x34,0xb,1),
                                     (0x34,0xf,1),(0x34,0x17,0),(0x24,5,0)][i];
                assert_eq!(&packet[..3], &[cmd,1,sub]); assert_eq!(packet.len(),4);
                let mut ack = vec![cmd+0x10,2,sub,val]; ack.push(checksum(&ack)); (self.feed)(&ack);
            } else {
                let start = (i-6)*1024;
                assert_eq!(&packet[..14], &[0x10,12,0,0,7,0xe0,0x23,0x24,0,(start>>16) as u8,(start>>8) as u8,0,4,0]);
                assert_eq!(packet.len(),15);
                let mut response = vec![9,4,5,0,0,7,0xe8,0x63];
                response.extend((start..start+1024).map(value)); response.push(checksum(&response));
                let mut stream = vec![0x20,1,0,0xde]; stream.extend(response);
                if i == 7 {
                    match self.mode {
                        Mode::Stall => return std::future::pending().await,
                        Mode::Lost => { (self.feed)(&stream[..20]); (self.drop_link)(); return Ok(()); }
                        Mode::Silence => { (self.feed)(&stream[..20]); return Ok(()); }
                        Mode::Full => ()
                    }
                }
                for chunk in stream.chunks(20) { (self.feed)(chunk); }
            }
            Ok(())
        })
    }
}
fn run(mode: Mode) -> (Result<Vec<u8>, Failure>, usize) {
    let (rx, feed, drop_link) = Reader::channel();
    let writes = Rc::new(Cell::new(0));
    let ms = if matches!(mode,Mode::Full) {1000} else {100};
    let tx = Peer {feed: move |b: &[u8]| feed(b), drop_link: move || drop_link(String::new()), writes:writes.clone(), mode};
    let image = read_image(rx,tx,ms);
    (image,writes.get())
}
#[test] fn complete_image_over_notification_bridge() {
    let (image,n)=run(Mode::Full); let image=image.unwrap();
    assert_eq!(n,2054); assert_eq!(image.len(),2097152);
    assert!(image.iter().enumerate().all(|(i,&b)| b==value(i)));
}
#[test] fn stalled_gatt_write_returns_without_replay() {
    assert_eq!(run(Mode::Stall),(Err(Failure::WriteTimeout),8));
}
#[test] fn lost_link_discards_image() {
    assert_eq!(run(Mode::Lost),(Err(Failure::Read(RxError::Disconnected)),8));
}
#[test] fn missing_notification_expires_without_replay() {
    assert_eq!(run(Mode::Silence),(Err(Failure::Read(RxError::Timeout)),8));
}
