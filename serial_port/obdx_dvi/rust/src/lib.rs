//! SPDX-License-Identifier: GPL-3.0-only
//! Bounded C ABI over the pinned library codec; no session manager or I/O.

pub mod ble_rx;
#[cfg(target_os = "macos")]
pub mod ble_pages;

use obd_session_rs::link::dvi::codec::{self, DviFrame, FrameParser};
use std::{ptr, slice};
const MAX_DATA: usize = 4096;

#[repr(C)]
pub struct Decoded {
    pub kind: u32,
    pub id: u32,
    pub command: u8,
    pub error: u8,
    pub length: u16,
    pub data: [u8; MAX_DATA],
}

unsafe fn input<'a>(data: *const u8, length: usize) -> Option<&'a [u8]> {
    if length > MAX_DATA + 4 || (length != 0 && data.is_null()) { return None; }
    if length == 0 { Some(&[]) } else { Some(slice::from_raw_parts(data, length)) }
}
unsafe fn copy_output(bytes: &[u8], out: *mut u8, capacity: usize) -> i32 {
    if out.is_null() || bytes.len() > capacity { return -2; }
    ptr::copy(bytes.as_ptr(), out, bytes.len());
    bytes.len() as i32
}

/// Buffers must reference valid allocations of their specified lengths; null is allowed only for empty input.
#[no_mangle]
pub unsafe extern "C" fn obdx_encode_frame(
    command: u8, data: *const u8, length: usize, out: *mut u8, capacity: usize,
) -> i32 {
    let Some(data) = input(data,length) else { return -1; };
    if length > MAX_DATA || (length > 255 && command != 9 && command != 0x11) { return -1; }
    match std::panic::catch_unwind(|| codec::frame(command,data)) {
        Ok(bytes) => copy_output(&bytes,out,capacity), Err(_) => -5,
    }
}

/// Only single-frame diagnostic payloads are permitted until the VX transmit contract is qualified.
#[no_mangle]
pub unsafe extern "C" fn obdx_encode_can(
    id: u32, data: *const u8, length: usize, out: *mut u8, capacity: usize,
) -> i32 {
    if id > 0x7ff || length == 0 || length > 7 { return -1; }
    let Some(data) = input(data,length) else { return -1; };
    match std::panic::catch_unwind(|| codec::tx_can(id,false,data)) {
        Ok(bytes) => copy_output(&bytes,out,capacity), Err(_) => -5,
    }
}

/// Candidate adapter-managed ISO-TP path; not a general multi-frame transmit API.
#[no_mangle]
pub unsafe extern "C" fn obdx_encode_lf79103p_page(address: u32, out: *mut u8, capacity: usize) -> i32 {
    if address >= 0x20_0000 || address % 1024 != 0 { return -1; }
    let [a, b, c, d] = address.to_be_bytes();
    let request = [0x23, 0x24, a, b, c, d, 4, 0];
    copy_output(&codec::tx_can(0x7e0, false, &request), out, capacity)
}

/// Returns the complete bounded envelope size, zero for an incomplete header, or a negative error.
#[no_mangle]
pub unsafe extern "C" fn obdx_frame_size(data: *const u8, length: usize) -> i32 {
    let Some(bytes) = input(data,length) else { return -1; };
    if bytes.is_empty() { return 0; }
    if !matches!(bytes[0], 8 | 9 | 0x20 | 0x21 | 0x32 | 0x34 | 0x35 | 0x41 | 0x44 | 0x7f) { return -3; }
    let large = bytes[0] == 9 || bytes[0] == 0x21;
    let header = if large {3} else {2};
    if bytes.len() < header { return 0; }
    let n = if large { (bytes[1] as usize)*256 + bytes[2] as usize } else { bytes[1] as usize };
    if n > MAX_DATA { return -3; }
    (header+n+1) as i32
}

/// Decode exactly one envelope. Output remains untouched on all failures.
#[no_mangle]
pub unsafe extern "C" fn obdx_decode(data: *const u8, length: usize, out: *mut Decoded) -> i32 {
    if out.is_null() { return -1; }
    let size = obdx_frame_size(data,length);
    if size <= 0 || size as usize != length { return -3; }
    let Some(bytes) = input(data,length) else { return -1; };
    if codec::checksum(&bytes[..length-1]) != bytes[length-1] { return -4; }
    let parsed = std::panic::catch_unwind(|| FrameParser::new().feed(bytes));
    let Ok(mut frames) = parsed else { return -5; };
    if frames.len() != 1 { return -3; }
    let mut decoded = Decoded {kind:0,id:0,command:0,error:0,length:0,data:[0;MAX_DATA]};
    let payload = match frames.remove(0) {
        DviFrame::Rx(rx) => { decoded.kind=1; decoded.id=rx.id; rx.data },
        DviFrame::Reply{cmd,data} => { decoded.kind=2; decoded.command=cmd; data },
        DviFrame::Error{cmd,code} => { decoded.kind=3; decoded.command=cmd; decoded.error=code; Vec::new() },
    };
    if payload.len() > MAX_DATA { return -3; }
    decoded.length=payload.len() as u16;
    decoded.data[..payload.len()].copy_from_slice(&payload);
    ptr::write(out,decoded);
    0
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::ptr;
    fn decoded() -> Decoded { Decoded {kind:0,id:0,command:0,error:0,length:0,data:[0;4096]} }
    #[test]
    fn ble_byte_transport_is_selected_only_on_macos() {
        use obd_session_rs::transport::router::{route, Route};
        #[cfg(target_os = "macos")]
        {
            use obd_session_rs::transport::{ble::BleTransport, byte::ByteTransport};
            fn assert_byte_transport<T: ByteTransport>() {}
            assert_byte_transport::<BleTransport>();
        }
        // route() classifies a string only. Never discover or open a connector here.
        let expected = if cfg!(target_os = "macos") { Route::Rust } else { Route::Host };
        assert_eq!(route("ble:offline-fixture"), expected);
        assert_eq!(route("rfcomm:offline-fixture"), Route::Host);
    }
    #[test]
    fn library_frame_crosses_c_boundary() {
        let mut out = [0_u8; 4];
        let n = unsafe { obdx_encode_frame(0x22, [0].as_ptr(), 1, out.as_mut_ptr(), out.len()) };
        assert_eq!(n, 4); assert_eq!(out, [0x22,1,0,0xdc]);
    }
    #[test]
    fn pointers_and_capacity_are_checked_without_writes() {
        let mut out=[0xaa_u8;4];
        assert!(unsafe { obdx_encode_frame(0x22, ptr::null(), 1, out.as_mut_ptr(), 4) } < 0);
        assert!(unsafe { obdx_encode_frame(0x22, [0].as_ptr(), 1, out.as_mut_ptr(), 3) } < 0);
        assert_eq!(out,[0xaa;4]);
        assert!(unsafe { obdx_encode_can(0x7e0, [1].as_ptr(), 1, ptr::null_mut(), 9) } < 0);
    }
    #[test]
    fn can_encoder_is_single_frame_only() {
        let mut out=[0_u8;32];
        assert!(unsafe { obdx_encode_can(0x7e0,[9,6].as_ptr(),2,out.as_mut_ptr(),32) } > 0);
        assert!(unsafe { obdx_encode_can(0x800,[1].as_ptr(),1,out.as_mut_ptr(),32) } < 0);
        assert!(unsafe { obdx_encode_can(0x7e0,[0;8].as_ptr(),8,out.as_mut_ptr(),32) } < 0);
    }
    #[test]
    fn split_header_and_oversize_rejected() {
        assert_eq!(unsafe { obdx_frame_size([9].as_ptr(),1) },0);
        assert_eq!(unsafe { obdx_frame_size([9,0].as_ptr(),2) },0);
        assert!(unsafe { obdx_frame_size([9,0xff,0xff].as_ptr(),3) } < 0);
        assert!(unsafe { obdx_frame_size([0xff,0].as_ptr(),2) } < 0);
    }
    #[test]
    fn library_parser_exposes_rx_reply_and_error() {
        let mut out=decoded();
        let rx=[0x08,0x06,0,0,7,0xe8,1,0x60,0xa1];
        assert_eq!(unsafe { obdx_decode(rx.as_ptr(),rx.len(),&mut out) },0);
        assert_eq!((out.kind,out.id,out.length),(1,0x7e8,2));
        assert_eq!(&out.data[..2], &[1,0x60]);
        let ack=[0x20,1,0,0xde];
        assert_eq!(unsafe { obdx_decode(ack.as_ptr(),ack.len(),&mut out) },0);
        assert_eq!((out.kind,out.command),(2,0x20));
        let err=[0x7f,2,0x22,5,0x57];
        assert_eq!(unsafe { obdx_decode(err.as_ptr(),err.len(),&mut out) },0);
        assert_eq!((out.kind,out.command,out.error),(3,0x22,5));
    }
    #[test]
    fn corrupt_or_truncated_packets_do_not_replace_output() {
        let mut out=decoded(); out.kind=77;
        for bytes in [&[0x20,1,0,0xdf][..], &[0x20,1,0][..]] {
            assert!(unsafe { obdx_decode(bytes.as_ptr(),bytes.len(),&mut out) } < 0);
            assert_eq!(out.kind,77);
        }
        assert!(unsafe { obdx_decode(ptr::null(),3,&mut out) } < 0);
        assert!(unsafe { obdx_decode([0].as_ptr(),1,ptr::null_mut()) } < 0);
    }
}
