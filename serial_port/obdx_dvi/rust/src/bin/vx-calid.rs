// SPDX-License-Identifier: GPL-3.0-only
//! Standalone macOS diagnostic. Nothing runs on construction or without an explicit CLI verb.
#[cfg(target_os = "macos")]
mod mac {
    use btleplug::{api::{Central, CentralEvent, CharPropFlags, Manager as _, Peripheral as _, ScanFilter, ValueNotification, WriteType, Characteristic}, platform::{Manager, Peripheral}};
    use futures::{FutureExt, Stream, StreamExt};
    use obd_session_rs::link::dvi::codec::{checksum, frame, tx_can};
    use std::{future::Future, pin::Pin, time::Duration};
    use tokio::time::timeout;
    type Result<T> = std::result::Result<T, String>;
    const NUS:u128=0x6e400001_b5a3_f393_e0a9_e50e24dcca9e;
    const TX:u128=0x6e400002_b5a3_f393_e0a9_e50e24dcca9e;
    const RX:u128=0x6e400003_b5a3_f393_e0a9_e50e24dcca9e;
    const PREFLIGHT:&[(u8,u8,u8)]=&[(0x31,1,2),(0x34,0x15,6),(0x31,2,0), // HSCAN, 500 kbit/s, controller OFF
        (0x34,0xb,1),(0x34,0xf,1),(0x34,0x17,0),(0x34,0x21,0), // automatic ISO-TP, no RTR/extended address
        (0x24,3,0)]; // timestamps off; verify RX envelope on receipt
    async fn bounded<T,E:std::fmt::Display>(name:&str, f:impl Future<Output=std::result::Result<T,E>>) -> Result<T> {
        timeout(Duration::from_secs(4), f).await.map_err(|_|format!("{name}: timeout"))?.map_err(|e|format!("{name}: {e}"))
    }
    trait Io {
        fn idle(&mut self)->Result<()>;
        async fn put(&mut self,b:&[u8])->Result<()>;
        async fn next(&mut self)->Result<(u8,Vec<u8>)>;
    }
    struct Link<'a>{p:&'a Peripheral,tx:Characteristic,stream:Pin<Box<dyn Stream<Item=ValueNotification>+Send>>,buf:Vec<u8>}
    impl Io for Link<'_>{
        fn idle(&mut self)->Result<()> {
            if !self.buf.is_empty() || self.stream.next().now_or_never().is_some() {Err("unsolicited input or closed stream".into())} else {Ok(())}
        }
        async fn put(&mut self,b:&[u8])->Result<()>{
            bounded("BLE write",self.p.write(&self.tx,b,WriteType::WithResponse)).await
        }
        async fn next(&mut self)->Result<(u8,Vec<u8>)>{
            bounded("DVI reply",async {
                loop {
                    if let Some((cmd,data))=take_frame(&mut self.buf)? {return Ok::<_,String>((cmd,data));}
                    let n=self.stream.next().await.ok_or("disconnected")?;
                    if n.uuid.as_u128()!=RX || n.value.is_empty() || n.value.len()>512-self.buf.len(){return Err("unexpected notification".into());}
                    self.buf.extend(n.value);
                }
            }).await
        }
    }
    fn take_frame(buf:&mut Vec<u8>)->Result<Option<(u8,Vec<u8>)>>{
        if buf.is_empty(){return Ok(None);}
        let cmd=buf[0];
        if !matches!(cmd,8|9|0x20|0x32|0x34|0x41|0x44|0x7f){return Err("unrecognized DVI envelope or text mode".into());}
        let h=if cmd==9{3}else{2}; if buf.len()<h{return Ok(None);}
        let n=if h==3{usize::from(u16::from_be_bytes([buf[1],buf[2]]))}else{usize::from(buf[1])};
        if n>250{return Err("oversize CALID envelope".into());}
        let end=h+n; if buf.len()<=end{return Ok(None);}
        if checksum(&buf[..end])!=buf[end]{return Err("DVI checksum mismatch".into());}
        let b=buf[h..end].to_vec();buf.drain(..=end);Ok(Some((cmd,b)))
    }
    async fn get(io:&mut impl Io,cmd:u8,args:&[u8],expected:&[u8])->Result<()> {
        io.idle()?;io.put(&frame(cmd,args)).await?;
        let (c,b)=io.next().await?;
        if c!=cmd+0x10 || b.strip_prefix(args)!=Some(expected){
            // Report only setting replies and explicit DVI errors, never unsolicited CAN payloads.
            let detail=if c==cmd+0x10 || c==0x7f {format!("{b:02x?}")} else {"(payload omitted)".into()};
            return Err(format!("adapter command {cmd:02x}/{args:02x?}: reply {c:02x} {detail}, expected {:02x} {args:02x?} + {expected:02x?}",cmd+0x10));
        }
        Ok(())
    }
    #[cfg(test)] fn calid(cmd:u8,b:&[u8])->Result<String>{mode09(cmd,b,4)}
    // Mode 09 identification. PID 04 carries one 16-byte ASCII calibration ID. PID 06 carries
    // 4-byte calibration verification numbers: a tune fingerprint, not calibration content.
    fn mode09(cmd:u8,b:&[u8],pid:u8)->Result<String>{
        if !matches!(cmd,0x08|0x09){return Err("not a legacy CAN receive envelope".into());}
        let address=b.get(..4).ok_or_else(||format!("short CAN address: {} bytes",b.len()))?;
        let id=u32::from_be_bytes(address.try_into().unwrap());
        if id!=0x7e8{return Err(format!("unexpected CAN address {id:#010x}; expected 0x7e8"));}
        let data=&b[4..];
        // A reassembled body may retain its ISO-TP length: a first-frame length or a
        // single-frame length. Every Mode 09 payload starts with 0x49, which no valid
        // single-frame length can equal, so stripping a complete body is unambiguous.
        // Never strip a header from a CAN fragment.
        let payload=match data {
            [0x10,n,body @ ..] if *n as usize==body.len() => body,
            [n,body @ ..] if *n<=7 && *n as usize==body.len() => body,
            _ => data,
        };
        if let [0x7f,0x09,reason]=payload{return Err(format!("negative Mode 09 response, code {reason:#04x}"));}
        let s=payload.strip_prefix(&[0x49,pid]).ok_or_else(||{
            let header=&payload[..payload.len().min(3)];
            format!("0x7e8: {} data bytes; prefix {header:02x?}, expected [49, {pid:02x}, ..]",payload.len())
        })?;
        let (&count,items)=s.split_first().ok_or("Mode 09 response carries no item count")?;
        match pid {
            4 => {
                if count!=1 || items.len()!=16{return Err("expected one 16-byte calibration ID".into());}
                let end=items.iter().rposition(|&v|v!=0 && v!=b' ').map_or(0,|i|i+1);
                if end==0 || !items[..end].iter().all(|&x|x.is_ascii_graphic()||x==b' '){return Err("invalid calibration ID text".into());}
                Ok(String::from_utf8(items[..end].to_vec()).unwrap())
            }
            6 => {
                if !(1..=4).contains(&count) || items.len()!=4*count as usize{return Err("expected 1 to 4 four-byte verification numbers".into());}
                Ok(items.chunks(4).map(|c|c.iter().map(|v|format!("{v:02X}")).collect::<String>()).collect::<Vec<_>>().join(" "))
            }
            _ => Err("unsupported Mode 09 parameter".into()),
        }
    }
    // Require the full power-on PASS slot before borrowing it. No user filter is overwritten.
    const SLOT: [u8;3] = [0,0,0]; // configuration, slot 0, standard frame
    const DEFAULT: [u8;14] = [0,0,0,0,0,0,0,0,7,0xff,0,0,0,0];
    const FLOW: [u8;14] = [1,1,0,0,7,0xe8,0,0,7,0xff,0,0,7,0xe0];

    async fn set_slot(io:&mut impl Io, value:&[u8;14])->Result<()> {
        let args=[&SLOT[..],value].concat();
        get(io,0x34,&args,&[]).await?; // SET must echo the full record
        get(io,0x34,&SLOT,value).await
    }

    // `query` names the single Mode 09 parameter to request: 4 or 6. None sends nothing to the ECU.
    async fn run(io:&mut impl Io, query:Option<u8>)->Result<Option<String>> {
        // This HW/FW profile has no receive-format GET. Its RX command identifies the
        // envelope on the wire. Do not accept an error reply in place of a setting.
        get(io,0x22,&[1],&[1,0,1,0]).await?;
        get(io,0x22,&[0],&[1,0,0,0]).await?;
        for &(cmd,sub,want) in PREFLIGHT {get(io,cmd,&[sub],&[want]).await?;}
        for sub in [0x1c,0x1f] {for slot in 0..8 {get(io,0x34,&[sub,slot],&[0]).await?;}}
        get(io,0x34,&[6],&[0]).await?; // hardware filter table
        for (extended,n) in [(0,28),(1,8)] {
            for slot in 0..n {get(io,0x34,&[5,slot,extended],&[0]).await?;}
        }
        get(io,0x34,&SLOT,&DEFAULT).await?;
        io.idle()?;
        let Some(pid)=query else {return Ok(None);};
        if !matches!(pid,4|6){return Err("unsupported Mode 09 parameter; no ECU request sent".into());}
        let result=async {
            set_slot(io,&FLOW).await?;
            get(io,0x31,&[2,1],&[]).await?;
            get(io,0x31,&[2],&[1]).await?;
            query_once(io,pid).await
        }.await;
        // Also clean up after a missing SET/enable ACK: it may have taken effect.
        // Send OFF even with unread input; never restore a slot on an unverified active bus.
        let cleanup=async {
            io.put(&frame(0x31,&[2,0])).await?;
            if io.next().await?!=(0x41,vec![2,0]) {return Err("OFF acknowledgement missing".into());}
            get(io,0x31,&[2],&[0]).await?;
            set_slot(io,&DEFAULT).await?;
            get(io,0x31,&[2],&[0]).await?;
            io.idle()
        }.await;
        if let Err(e)=cleanup {return Err(format!("OFF/filter restoration not verified: {e}; do not retry; disconnect VX power"));}
        result
    }
    async fn query_once(io:&mut impl Io,pid:u8)->Result<Option<String>> {
        io.idle()?;
        // Only diagnostic request. The VX handles ISO-TP flow control for this pair.
        io.put(&tx_can(0x7e0,false,&[9,pid])).await?;
        if io.next().await?!=(0x20,vec![0]){return Err("no matching adapter acknowledgement; not retrying".into());}
        let (c,b)=io.next().await?;
        let id=mode09(c,&b,pid)?;io.idle()?;Ok(Some(id))
    }
    async fn session(p:&Peripheral,query:Option<u8>)->Result<Option<String>> {
        bounded("service discovery",p.discover_services()).await?;
        let chars=p.characteristics();let find=|id,prop|chars.iter().find(|c|c.service_uuid.as_u128()==NUS&&c.uuid.as_u128()==id&&c.properties.contains(prop)).cloned().ok_or("required Nordic UART endpoint absent");
        let tx=find(TX,CharPropFlags::WRITE)?;let rx=find(RX,CharPropFlags::NOTIFY)?;
        let stream=bounded("notification stream",p.notifications()).await?;
        bounded("subscribe",p.subscribe(&rx)).await?;
        run(&mut Link{p,tx,stream,buf:vec![]},query).await
    }
    async fn probe(query:Option<u8>)->Result<Option<String>> {
        let m=bounded("Bluetooth manager",Manager::new()).await?;
        let mut ads=bounded("Bluetooth adapters",m.adapters()).await?;
        if ads.len()!=1{return Err("expected exactly one local BLE adapter".into());}let a=ads.pop().unwrap();
        let mut events=bounded("advertisement events",a.events()).await?;
        let mut seen=std::collections::HashSet::new();
        bounded("start scan",a.start_scan(ScanFilter::default())).await?;
        let window=tokio::time::Instant::now()+Duration::from_secs(5);
        while let Ok(Some(ev))=tokio::time::timeout_at(window,events.next()).await {
            match ev {
                CentralEvent::DeviceDiscovered(id)|CentralEvent::DeviceUpdated(id)|CentralEvent::ServicesAdvertisement{id,..}|
                CentralEvent::ManufacturerDataAdvertisement{id,..}|CentralEvent::ServiceDataAdvertisement{id,..}=>{seen.insert(id);},_=>()
            }
            if tokio::time::Instant::now()>=window{break;}
        }
        bounded("stop scan",a.stop_scan()).await?;
        let mut matches=Vec::new(); for p in bounded("peripherals",a.peripherals()).await? {
            if seen.contains(&p.id()) && bounded("advertisement",p.properties()).await?.and_then(|s|s.local_name).map_or(false,|s|s.to_ascii_uppercase().contains("OBDX")){matches.push(p);}
        }
        if matches.len()!=1{return Err("expected one OBDX candidate; no connection attempted".into());}let p=matches.pop().unwrap();
        if bounded("link state",p.is_connected()).await?{return Err("adapter already connected".into());}
        let result=match bounded("connect",p.connect()).await {Ok(())=>session(&p,query).await,Err(e)=>Err(e)};
        let close=bounded("disconnect",p.disconnect()).await;
        match (result,close){(Ok(v),Ok(()))=>Ok(v),(Err(e),Ok(()))=>Err(e),(r,Err(e))=>Err(format!("{r:?}; {e}"))}
    }
    pub fn main()->Result<()> {
        let args:Vec<_>=std::env::args().skip(1).collect();
        let query=match args.as_slice(){[v] if v=="--read-calid-once"=>Some(4),[v] if v=="--read-cvn-once"=>Some(6),[v] if v=="--check-adapter"=>None,
            []=>{println!("vx-calid --check-adapter | --read-calid-once | --read-cvn-once (requires prepared DVI adapter)");return Ok(());},_=>return Err("invalid arguments; radio not opened".into())};
        let rt=tokio::runtime::Builder::new_multi_thread().worker_threads(1).enable_time().build().map_err(|e|e.to_string())?;
        let label=if query==Some(6){"Calibration verification number"}else{"Calibration ID"};
        match rt.block_on(probe(query))?{Some(id)=>println!("{label}: {id}; controller OFF and original filter verified."),None=>println!("Adapter settings verified; ECU response format not tested. No ECU request sent.")};Ok(())
    }
    #[cfg(test)] mod tests;
}
#[cfg(target_os="macos")] fn main()->Result<(),String>{mac::main()}
#[cfg(not(target_os="macos"))] fn main(){eprintln!("vx-calid requires macOS");std::process::exit(2);}
