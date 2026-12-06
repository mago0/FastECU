// SPDX-License-Identifier: GPL-3.0-only
//! Standalone first-page qualification probe. No file output or full-image entry point.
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
                    if n.uuid.as_u128()!=RX || n.value.is_empty() || n.value.len()>1550-self.buf.len(){return Err("unexpected notification".into());}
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
        if n>1031{return Err("oversize page envelope".into());}
        let end=h+n; if buf.len()<=end{return Ok(None);}
        if checksum(&buf[..end])!=buf[end]{return Err("DVI checksum mismatch".into());}
        let b=buf[h..end].to_vec();buf.drain(..=end);Ok(Some((cmd,b)))
    }
    async fn get(io:&mut impl Io,cmd:u8,args:&[u8],expected:&[u8])->Result<()> {
        let context=|e:String|format!("adapter {cmd:02X}/{args:02X?}: {e}");
        io.idle().map_err(&context)?;io.put(&frame(cmd,args)).await.map_err(&context)?;
        let (c,b)=io.next().await.map_err(&context)?;
        if c!=cmd+0x10 || b.strip_prefix(args)!=Some(expected){
            // Report only setting replies and explicit DVI errors, never unsolicited CAN payloads.
            let detail=if c==cmd+0x10 || c==0x7f {format!("{b:02x?}")} else {"(payload omitted)".into()};
            return Err(format!("adapter command {cmd:02x}/{args:02x?}: reply {c:02x} {detail}, expected {:02x} {args:02x?} + {expected:02x?}",cmd+0x10));
        }
        Ok(())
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

    async fn preflight(io:&mut impl Io)->Result<()> {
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
        io.idle()
    }
    async fn run(io:&mut impl Io, query:bool)->Result<Option<String>> {
        preflight(io).await.map_err(|e|format!("preflight; no ECU request sent: {e}"))?;
        if !query{return Ok(None);}
        let result=async {
            let setup=|e:String|format!("adapter setup; no ECU request sent: {e}");
            set_slot(io,&FLOW).await.map_err(&setup)?;
            get(io,0x31,&[2,1],&[]).await.map_err(&setup)?;
            get(io,0x31,&[2],&[1]).await.map_err(&setup)?;
            query_once(io).await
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
        if let Err(e)=cleanup {
            let stage=result.as_ref().err().map(String::as_str).unwrap_or("page validated; digest withheld");
            return Err(format!("{stage}; OFF/filter restoration not verified: {e}; do not retry; disconnect VX power"));
        }
        result.map_err(|e|format!("{e}; controller OFF and original filter verified"))
    }
    fn page(cmd:u8,body:&[u8])->Result<&[u8]> {
        let data=body.strip_prefix(&[0,0,7,0xe8]).ok_or("wrong page response address")?;
        if matches!(cmd,8|9) {
            match data {
                [0x7f,0x23,n] | [3,0x7f,0x23,n] => return Err(format!("ECU returned 7F 23 {n:02X}; stopped without retry")),
                _=>{}
            }
        }
        if cmd!=9 {
            // A short frame can be ISO-TP control, a fragment, or a padded negative.
            // Report its header only. Never treat it as a page or send another frame.
            if cmd==8 && data.len()<=8 {
                if let [3,0x7f,0x23,n,..]=data {
                    return Err(format!("ECU returned 7F 23 {n:02X} in a padded single frame; stopped without retry"));
                }
            }
            let header=&data[..data.len().min(4)];
            return Err(format!("expected large page; DVI {cmd:02X}, address 0x7E8, {} data bytes, prefix {header:02X?}",data.len()));
        }
        // Allow retained first-frame length only when it describes exactly service + page.
        let pdu=match data {
            [0x14,0x01,p @ ..] if p.len()==1025 => p,
            p if p.len()==1025 => p,
            _=>return Err(format!("unexpected page response length: {}",data.len()))
        };
        pdu.strip_prefix(&[0x63]).ok_or("not a positive memory-read reply".into())
    }
    async fn query_once(io:&mut impl Io)->Result<Option<String>> {
        io.idle().map_err(|e|format!("before page submission; no ECU request sent: {e}"))?;
        // The sole vehicle request: read the first 1024 bytes. No address or size input.
        io.put(&tx_can(0x7e0,false,&[0x23,0x24,0,0,0,0,4,0])).await
            .map_err(|e|format!("page submission attempted; delivery unknown: {e}"))?;
        if io.next().await.map_err(|e|format!("waiting for page transmit acknowledgement: {e}"))?!=(0x20,vec![0]){
            return Err("no matching transmit acknowledgement; stopped".into());
        }
        let after_ack=|e:String|format!("page transmit acknowledged: {e}");
        let (cmd,b)=io.next().await.map_err(&after_ack)?;
        let data=page(cmd,&b).map_err(&after_ack)?;
        io.idle().map_err(&after_ack)?;
        // Only the digest escapes the transaction, never raw page data or a partial file.
        Ok(Some(digest(data)?))
    }
    fn digest(data:&[u8])->Result<String> {
        // CommonCrypto is part of libSystem on macOS; no additional dependency.
        extern "C" { fn CC_SHA256(data:*const u8,len:u32,out:*mut u8)->*mut u8; }
        if data.len()!=1024{return Err("incomplete page".into());}
        let mut hash=[0u8;32];
        if unsafe {CC_SHA256(data.as_ptr(),1024,hash.as_mut_ptr())}.is_null(){return Err("page hash failed".into());}
        Ok(hash.iter().map(|b|format!("{b:02x}")).collect())
    }
    async fn session(p:&Peripheral,query:bool)->Result<Option<String>> {
        bounded("service discovery",p.discover_services()).await?;
        let chars=p.characteristics();let find=|id,prop|chars.iter().find(|c|c.service_uuid.as_u128()==NUS&&c.uuid.as_u128()==id&&c.properties.contains(prop)).cloned().ok_or("required Nordic UART endpoint absent");
        let tx=find(TX,CharPropFlags::WRITE)?;let rx=find(RX,CharPropFlags::NOTIFY)?;
        let stream=bounded("notification stream",p.notifications()).await?;
        bounded("subscribe",p.subscribe(&rx)).await?;
        run(&mut Link{p,tx,stream,buf:vec![]},query).await
    }
    async fn probe(query:bool)->Result<Option<String>> {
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
        match (result,close){(Ok(v),Ok(()))=>Ok(v),(Err(e),Ok(()))=>Err(e),(Err(stage),Err(e))=>Err(format!("{stage}; disconnect failed: {e}")),(Ok(_),Err(e))=>Err(format!("disconnect failed: {e}"))}
    }
    pub fn main()->Result<()> {
        let args:Vec<_>=std::env::args().skip(1).collect();
        let query=match args.as_slice(){[v] if v=="--read-first-page-once"=>true,[v] if v=="--check-adapter"=>false,
            []=>{println!("vx-page-once --check-adapter | --read-first-page-once (requires prepared DVI adapter)");return Ok(());},_=>return Err("invalid arguments; radio not opened".into())};
        let rt=tokio::runtime::Builder::new_multi_thread().worker_threads(1).enable_time().build().map_err(|e|e.to_string())?;
        match rt.block_on(probe(query))?{Some(id)=>println!("Page 0: 1024 bytes, SHA-256 {id}; controller OFF and original filter verified."),None=>println!("Adapter settings verified; ECU response format not tested. No ECU request sent.")};Ok(())
    }
    #[cfg(test)] #[path="page_tests.rs"] mod tests;
}
#[cfg(target_os="macos")] fn main()->Result<(),String>{mac::main()}
#[cfg(not(target_os="macos"))] fn main(){eprintln!("vx-page-once requires macOS");std::process::exit(2);}
