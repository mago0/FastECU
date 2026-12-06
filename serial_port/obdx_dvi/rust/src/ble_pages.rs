// SPDX-License-Identifier: GPL-3.0-only
//! Fixed image operation on an already-owned BLE link. No discovery, connection or session setup.
use crate::ble_rx::{Reader, RxError};
use btleplug::{api::{CharPropFlags, Characteristic, Peripheral as _, WriteType}, platform::Peripheral};
use futures::StreamExt;
use std::{ffi::c_void, future::Future, panic::{catch_unwind, AssertUnwindSafe}, pin::Pin, slice,
          time::{Duration, Instant}};
use tokio::{runtime::{Builder, Handle, Runtime}, time::timeout_at};

pub type WriteFuture<'a> = Pin<Box<dyn Future<Output = Result<(), ()>> + 'a>>;
/// The returned future must yield on backpressure. No blocking or background write retries.
pub trait GattTx { fn write<'a>(&'a mut self, data: &'a [u8]) -> WriteFuture<'a>; }

// Construction inspects cached service metadata only.
struct PreparedNusTx { peripheral: Peripheral, tx: Characteristic }
impl PreparedNusTx {
    fn new(peripheral: Peripheral) -> Option<Self> {
        let chars = peripheral.characteristics();
        let find = |uuid, prop| chars.iter().find(|c| {
            c.service_uuid.as_u128() == 0x6e400001_b5a3_f393_e0a9_e50e24dcca9e &&
            c.uuid.as_u128() == uuid && c.properties.contains(prop)
        });
        find(0x6e400003_b5a3_f393_e0a9_e50e24dcca9e, CharPropFlags::NOTIFY)?;
        let tx = find(0x6e400002_b5a3_f393_e0a9_e50e24dcca9e, CharPropFlags::WRITE)?.clone();
        Some(Self { peripheral, tx })
    }
}
impl GattTx for PreparedNusTx {
    fn write<'a>(&'a mut self, data: &'a [u8]) -> WriteFuture<'a> {
        Box::pin(async move { self.peripheral.write(&self.tx, data, WriteType::WithResponse).await.map_err(|_| ()) })
    }
}

#[derive(Debug, PartialEq, Eq)]
pub enum Failure { InvalidContext, NotificationStream, UnexpectedInput, Write, WriteTimeout, Read(RxError), PageRejected }
struct Wire<'a> { reader: Reader, tx: &'a mut dyn GattTx, runtime: Runtime, fault: Option<Failure> }
type Write = unsafe extern "C" fn(*mut c_void, u32, *const u8, usize) -> i32;
type Read = unsafe extern "C" fn(*mut c_void, u32, *mut u8, usize) -> i32;
extern "C" {
    fn obdx_read_ble_pages(ctx: *mut c_void, write: Write, read: Read, ms: u32, out: *mut u8, size: usize) -> i32;
}

// These callbacks run synchronously on one thread. C++ neither stores pointers nor calls back after return.
unsafe extern "C" fn write(ctx: *mut c_void, ms: u32, data: *const u8, len: usize) -> i32 {
    catch_unwind(AssertUnwindSafe(|| {
        let w = &mut *ctx.cast::<Wire>();
        if len == 0 || len > 20 || w.fault.is_some() { return -1; }
        let end = Instant::now() + Duration::from_millis(ms.into());
        if !w.reader.idle() { w.fault = Some(Failure::UnexpectedInput); return -1; }
        let bytes = slice::from_raw_parts(data, len);
        let result = w.runtime.block_on(async { timeout_at(end.into(),w.tx.write(bytes)).await });
        match result {
            Ok(Ok(())) if Instant::now() < end => 0,
            Ok(Err(())) => { w.fault = Some(Failure::Write); -1 }
            _ => { w.fault = Some(Failure::WriteTimeout); -1 }
        }
    })).unwrap_or(-1)
}
unsafe extern "C" fn read(ctx: *mut c_void, ms: u32, data: *mut u8, len: usize) -> i32 {
    catch_unwind(AssertUnwindSafe(|| {
        let w = &mut *ctx.cast::<Wire>();
        if w.fault.is_some() { return -1; }
        match w.reader.take_bytes(Instant::now() + Duration::from_millis(ms.into()), slice::from_raw_parts_mut(data,len)) {
            Ok(n) => n as i32,
            Err(e) => { w.fault = Some(Failure::Read(e)); -1 }
        }
    })).unwrap_or(-1)
}

/// Entry point for an exclusively owned, already-connected peripheral with NUS RX notifications
/// already enabled. No scan, subscription write, or connection here. Caller retires the link on error.
pub fn read_prepared_image(peripheral: Peripheral, page_ms: u32) -> Result<Vec<u8>, Failure> {
    if !(1..=60000).contains(&page_ms) || Handle::try_current().is_ok() { return Err(Failure::InvalidContext); }
    let tx = PreparedNusTx::new(peripheral).ok_or(Failure::InvalidContext)?;
    let rt = Builder::new_multi_thread().worker_threads(1).enable_time().build().map_err(|_| Failure::InvalidContext)?;
    let mut stream = rt.block_on(async {
        tokio::time::timeout(Duration::from_millis(page_ms.into()), tx.peripheral.notifications()).await
    }).map_err(|_| Failure::NotificationStream)?.map_err(|_| Failure::NotificationStream)?;
    let (reader, feed, closed) = Reader::channel();
    let task = rt.spawn(async move {
        while let Some(note) = stream.next().await {
            if note.uuid.as_u128() != 0x6e400003_b5a3_f393_e0a9_e50e24dcca9e { break; }
            feed(&note.value);
        }
        closed(String::new());
    });
    let result = read_image(reader, tx, page_ms);
    task.abort();
    result
}

/// Single-use RX context. Call on a synchronous worker, not an async runtime or UI thread.
/// Timeout ends this operation; it does not retract a write already submitted to the OS.
pub fn read_image(reader: Reader, mut tx: impl GattTx, page_ms: u32) -> Result<Vec<u8>,Failure> {
    if !(1..=60000).contains(&page_ms) || Handle::try_current().is_ok() { return Err(Failure::InvalidContext); }
    let runtime = Builder::new_current_thread().enable_time().build().map_err(|_| Failure::InvalidContext)?;
    let mut w = Wire { reader, tx: &mut tx, runtime, fault: None };
    let mut image = vec![0; 0x200000];
    let rc = unsafe { obdx_read_ble_pages((&mut w as *mut Wire).cast(), write, read, page_ms, image.as_mut_ptr(), image.len()) };
    if let Some(e) = w.fault { return Err(e); }
    if rc != 0 { return Err(Failure::PageRejected); }
    if !w.reader.idle() { return Err(Failure::UnexpectedInput); }
    Ok(image)
}
