use super::*;
use std::collections::VecDeque;

#[derive(Default)]
struct Mock { writes:Vec<Vec<u8>>, replies:VecDeque<(u8,Vec<u8>)> }
impl Io for Mock {
    fn idle(&mut self)->Result<()>{Ok(())}
    async fn put(&mut self,b:&[u8])->Result<()>{self.writes.push(b.to_vec());Ok(())}
    async fn next(&mut self)->Result<(u8,Vec<u8>)>{self.replies.pop_front().filter(|(c,_)|*c!=0xff).ok_or("simulated timeout".into())}
}
fn fixture()->Mock {
    let mut m=Mock::default(); m.replies.push_back((0x32,vec![1,1,0,1,0]));
    m.replies.push_back((0x32,vec![0,1,0,0,0]));
    for &(cmd,sub,v) in PREFLIGHT {m.replies.push_back((cmd+0x10,vec![sub,v]));}
    for sub in [0x1c,0x1f]{for slot in 0..8 {m.replies.push_back((0x44,vec![sub,slot,0]));}}
    m.replies.push_back((0x44,vec![6,0]));
    for (ext,n) in [(0,28),(1,8)]{for slot in 0..n{m.replies.push_back((0x44,vec![5,slot,ext,0]));}}
    m.replies.push_back((0x44,[&SLOT[..],&DEFAULT].concat()));
    m
}
fn setup(m:&mut Mock){
    let record=[&SLOT[..],&FLOW].concat();
    m.replies.extend([(0x44,record.clone()),(0x44,record),(0x41,vec![2,1]),(0x41,vec![2,1])]);
}
fn cleanup(m:&mut Mock){
    let record=[&SLOT[..],&DEFAULT].concat();
    m.replies.extend([(0x41,vec![2,0]),(0x41,vec![2,0]),(0x44,record.clone()),(0x44,record),(0x41,vec![2,0])]);
}
fn assert_cleanup(m:&Mock){
    let restore=frame(0x34,&[&SLOT[..],&DEFAULT].concat());
    assert!(m.writes.ends_with(&[frame(0x31,&[2,0]),frame(0x31,&[2]),restore,frame(0x34,&SLOT),frame(0x31,&[2])]));
}
fn eval(m:&mut Mock,query:bool)->Result<Option<String>>{futures::executor::block_on(run(m,query))}

fn body(pci:bool)->Vec<u8>{
    let mut b=vec![0,0,7,0xe8];if pci{b.extend([0x14,1]);}
    b.push(0x63);b.extend((0..1024).map(|i|i as u8));b
}
fn check_single_request(m:&Mock){
    let reqs:Vec<_>=m.writes.iter().filter(|w|w[0]==0x10 || w[0]==0x11).collect();
    assert_eq!(reqs,[&frame(0x10,&[0,0,7,0xe0,0x23,0x24,0,0,0,0,4,0])]);
    assert_cleanup(m);
}
#[test]fn complete_page_fragmentation_hash_and_cleanup(){
    for pci in [false,true]{
        let packet=frame(9,&body(pci));let mut buf=vec![];
        for chunk in packet[..packet.len()-1].chunks(20){buf.extend(chunk);assert_eq!(take_frame(&mut buf),Ok(None));}
        buf.push(*packet.last().unwrap());let ev=take_frame(&mut buf).unwrap().unwrap();
        let mut m=fixture();setup(&mut m);m.replies.extend([(0x20,vec![0]),ev]);cleanup(&mut m);
        assert_eq!(eval(&mut m,true).unwrap().unwrap(),"785b0751fc2c53dc14a4ce3d800e69ef9ce1009eb327ccf458afe09c242c26c9");
        check_single_request(&m);
    }
}
#[test]fn bad_address_service_length_or_checksum_cannot_pass(){
    for (idx,val) in [(3,0xe9),(4,0x10),(5,0),(6,0x62)]{let mut b=body(true);b[idx]=val;assert!(page(9,&b).is_err());}
    let mut b=body(true);b.pop();assert!(page(9,&b).is_err());assert!(page(8,&body(false)).is_err());
    let mut b=body(false);b.push(0);assert!(page(9,&b).is_err());
    let mut wire=frame(9,&body(true));*wire.last_mut().unwrap()^=1;assert!(take_frame(&mut wire).is_err());
    assert!(take_frame(&mut vec![9,4,8]).is_err());
}
#[test]fn denied_pending_timeout_or_bad_ack_stops_with_no_replay(){
    for events in [vec![(0xff,vec![])],vec![(0x20,vec![1])],
        vec![(0x20,vec![0]),(0xff,vec![])],
        vec![(0x20,vec![0]),(8,vec![0,0,7,0xe8,0x7f,0x23,0x33])],
        vec![(0x20,vec![0]),(8,vec![0,0,7,0xe8,3,0x7f,0x23,0x78])]] {
        let mut m=fixture();setup(&mut m);m.replies.extend(events);cleanup(&mut m);assert!(eval(&mut m,true).is_err());check_single_request(&m);
    }
}
#[test]fn short_reply_metadata_is_visible_but_never_a_page(){
    for (data,detail) in [
        (vec![3,0x7f,0x23,0x33,0,0,0,0],"7F 23 33 in a padded single frame"),
        (vec![0x30,0,0],"3 data bytes, prefix [30, 00, 00]"),
        (vec![0x14,1,0x63,0xab,0xcd,0xef,0xaa,0xbb],"8 data bytes, prefix [14, 01, 63, AB]")
    ]{
        let mut reply=vec![0,0,7,0xe8];reply.extend(data);
        let mut m=fixture();setup(&mut m);m.replies.extend([(0x20,vec![0]),(8,reply)]);cleanup(&mut m);
        let error=eval(&mut m,true).unwrap_err();assert!(error.contains(detail));assert!(!error.contains("CD, EF"));
        assert!(error.contains("controller OFF and original filter verified"));check_single_request(&m);
    }
}
#[test]fn unsafe_preflight_never_sends_memory_request(){
    for i in 0..fixture().replies.len(){let mut m=fixture();m.replies[i].0=0x7f;assert!(eval(&mut m,true).is_err());assert_eq!(m.writes.len(),i+1);assert!(!m.writes.iter().any(|w|w[0]==0x10));}
}
#[test]fn startup_failure_identifies_first_get_with_no_vehicle_transmit(){
    let mut m=Mock::default();let e=eval(&mut m,true).unwrap_err();
    assert!(e.contains("preflight; no ECU request sent: adapter 22/[01]"));
    assert_eq!(m.writes,[frame(0x22,&[1])]);
    assert!(take_frame(&mut b"ELM327 V2.1\r>".to_vec()).is_err());
}
#[test]fn reply_failure_is_not_reported_as_preflight_failure(){
    let mut m=fixture();setup(&mut m);m.replies.extend([(0x20,vec![0]),(0xff,vec![])]);cleanup(&mut m);
    let e=eval(&mut m,true).unwrap_err();assert!(e.contains("page transmit acknowledged"));
    assert!(e.contains("controller OFF and original filter verified"));check_single_request(&m);
}
#[test]fn no_digest_if_off_or_restore_unverified(){
    for i in 0..5{let mut m=fixture();setup(&mut m);m.replies.extend([(0x20,vec![0]),(9,body(true))]);let n=m.replies.len();cleanup(&mut m);m.replies.truncate(n+i);
    assert!(eval(&mut m,true).unwrap_err().contains("not verified"));}
}
