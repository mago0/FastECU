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
fn eval(m:&mut Mock,query:bool)->Result<Option<String>>{eval_pid(m,query.then_some(4))}
fn eval_pid(m:&mut Mock,query:Option<u8>)->Result<Option<String>>{futures::executor::block_on(run(m,query))}
fn cid()->Vec<u8>{let mut b=vec![0,0,7,0xe8,0x49,4,1];b.extend_from_slice(b"LF79103P");b.resize(23,0);b}
#[test] fn preflight_only_has_no_can_transmit(){let mut m=fixture();assert_eq!(eval(&mut m,false),Ok(None));assert!(m.writes.iter().all(|w|matches!(w[0],0x22|0x24|0x31|0x34)));assert_eq!(m.writes.len(),64);assert!(!m.writes.contains(&frame(0x24,&[5])));}
#[test] fn each_bad_preflight_stops_before_can(){for i in 0..fixture().replies.len(){let mut m=fixture();*m.replies[i].1.last_mut().unwrap()^=1;assert!(eval(&mut m,true).is_err());assert_eq!(m.writes.len(),i+1);assert!(m.writes.iter().all(|w|w[0]!=0x10));}}
#[test] fn unsolicited_receive_format_rejection_is_never_a_preflight_pass(){
    let mut m=fixture();
    let i=2+PREFLIGHT.iter().position(|&(cmd,sub,_)| (cmd,sub)==(0x24,3)).unwrap();
    m.replies[i]=(0x7f,vec![0x24,6]);
    let error=eval(&mut m,true).unwrap_err();
    assert!(error.contains("reply 7f [24, 06]"));
    assert_eq!(m.writes.len(),i+1);
    assert!(m.writes.iter().all(|w|w[0]!=0x10));
}
#[test] fn fixed_transcript_sends_only_one_addressed_query(){let mut m=fixture();setup(&mut m);m.replies.extend([(0x20,vec![0]),(8,cid())]);cleanup(&mut m);assert_eq!(eval(&mut m,true),Ok(Some("LF79103P".into())));assert_eq!(m.writes.iter().filter(|w|w[0]==0x10).count(),1);assert!(m.writes.contains(&vec![0x10,6,0,0,7,0xe0,9,4,0xf5]));assert_cleanup(&m);}
#[test] fn missing_ack_or_reply_never_retries(){for ack in [None,Some(0),Some(1)]{let mut m=fixture();setup(&mut m);if let Some(v)=ack{m.replies.push_back((0x20,vec![v]));}if ack!=Some(1){m.replies.push_back((0xff,vec![]));}cleanup(&mut m);assert!(eval(&mut m,true).is_err());assert_cleanup(&m);assert_eq!(m.writes.iter().filter(|w|w[0]==0x10).count(),1);}}
#[test] fn cid_is_not_assumed_and_malformed_responses_fail(){let mut other=cid();other[7..15].copy_from_slice(b"DONOR123");assert_eq!(calid(8,&other).unwrap(),"DONOR123");for (i,v) in [(3,0xe9),(4,0x7f),(5,6),(6,2),(8,0x1b)]{let mut b=cid();b[i]=v;assert!(calid(8,&b).is_err());}assert!(calid(8,&cid()[..22]).is_err());}
#[test] fn reports_mismatch_without_dumping_payload_or_accepting_it(){
    assert!(calid(8,&[0,0,7]).unwrap_err().contains("short CAN address"));
    assert!(calid(8,&[0,0,7,0xe9]).unwrap_err().contains("0x000007e9"));
    assert!(calid(8,&[0,0,7,0xe8,0x7f,9,0x12]).unwrap_err().contains("negative Mode 09 response, code 0x12"));
    let e=calid(8,&[0,0,7,0xe8,0x10,0x13,0x49,0xde,0xad]).unwrap_err();
    assert!(e.contains("5 data bytes; prefix [10, 13, 49]"));
    assert!(!e.contains("de, ad"));
}
#[test] fn retained_length_needs_the_entire_addressed_calid(){
    let mut b=cid();b.splice(4..4,[0x10,0x13]);
    b[9..17].copy_from_slice(b"TEST1234"); // synthetic, not the physical ID
    assert_eq!(calid(8,&b).unwrap(),"TEST1234");
    for n in 0..b.len(){assert!(calid(8,&b[..n]).is_err());}
    for (i,v) in [(3,0xe9),(4,0x11),(5,0x12),(6,0x48),(7,3),(8,2),(9,0xff)] {
        let mut bad=b.clone();bad[i]=v;assert!(calid(8,&bad).is_err());
    }
    b.push(0);assert!(calid(8,&b).is_err());
}
#[test] fn legacy_envelopes_need_complete_valid_cid_not_just_can_traffic(){
    // Synthetic examples, not a captured ECU ID. Split within both header and body.
    for cmd in [8,9] {
        let packet=frame(cmd,&cid());
        for split in 1..packet.len() {
            let mut buf=packet[..split].to_vec(); assert_eq!(take_frame(&mut buf),Ok(None));
            buf.extend_from_slice(&packet[split..]);
            let (c,b)=take_frame(&mut buf).unwrap().unwrap();
            assert_eq!(calid(c,&b).as_deref(),Ok("LF79103P")); assert!(buf.is_empty());
        }
        let mut damaged=packet; *damaged.last_mut().unwrap()^=1;
        assert!(take_frame(&mut damaged).is_err());
    }
    assert!(calid(8,&[0,0,1,0x40,1,2,3]).is_err());
    for cmd in [6,0x20,0x34,0x7f] {assert!(calid(cmd,&cid()).is_err());}
}
#[test] fn wrong_envelope_after_ack_cannot_publish_an_id_or_trigger_retry(){
    let mut m=fixture();setup(&mut m);m.replies.extend([(0x20,vec![0]),(0x34,cid())]);cleanup(&mut m);
    assert!(eval(&mut m,true).is_err());
    assert_eq!(m.writes.iter().filter(|w|w[0]==0x10).count(),1);
}
#[test] fn every_failed_setup_cleans_up_without_a_query(){
    for i in 0..4{
        let mut m=fixture();let n=m.replies.len();setup(&mut m);m.replies.truncate(n+i);
        m.replies.push_back((0xff,vec![]));cleanup(&mut m);
        assert!(eval(&mut m,true).is_err());assert_cleanup(&m);
        assert!(!m.writes.iter().any(|w|w[0]==0x10));
    }
}
#[test] fn no_id_is_published_if_cleanup_fails(){
    for i in 0..5{
        let mut m=fixture();setup(&mut m);m.replies.extend([(0x20,vec![0]),(8,cid())]);
        let n=m.replies.len();cleanup(&mut m);m.replies.truncate(n+i);
        assert!(eval(&mut m,true).unwrap_err().contains("not verified"));
        assert_eq!(m.writes.iter().filter(|w|w[0]==0x10).count(),1);
    }
}
#[test] fn split_coalesced_corrupt_and_oversize(){let mut b=vec![0x20,1];assert_eq!(take_frame(&mut b),Ok(None));b.extend([0,0xde]);b.extend(frame(8,&cid()));assert_eq!(take_frame(&mut b),Ok(Some((0x20,vec![0]))));assert_eq!(take_frame(&mut b),Ok(Some((8,cid()))));assert!(b.is_empty());assert!(take_frame(&mut vec![9,0xff,0xff]).is_err());assert!(take_frame(&mut vec![0x20,1,0,0]).is_err());}
// Synthetic verification numbers, not values from any ECU.
#[test] fn verification_numbers_need_exact_count_and_width(){
    let cvn=|items:&[u8],n:u8|{let mut b=vec![0,0,7,0xe8,0x49,6,n];b.extend_from_slice(items);mode09(8,&b,6)};
    assert_eq!(cvn(&[0xde,0xad,0xbe,0xef],1).unwrap(),"DEADBEEF");
    assert_eq!(cvn(&[1,2,3,4,0xa0,0xb0,0xc0,0xd0],2).unwrap(),"01020304 A0B0C0D0");
    for (items,n) in [(&[1,2,3][..],1),(&[1,2,3,4,5][..],1),(&[1,2,3,4][..],2),(&[][..],0),(&[1,2,3,4][..],0)]{
        assert!(cvn(items,n).is_err());
    }
    // A single frame may retain its length byte; 0x49 can never be mistaken for one.
    assert_eq!(mode09(8,&[0,0,7,0xe8,7,0x49,6,1,1,2,3,4],6).unwrap(),"01020304");
    assert!(mode09(8,&[0,0,7,0xe8,6,0x49,6,1,1,2,3,4],6).is_err());
    assert_eq!(calid(8,&cid()).unwrap(),"LF79103P"); // PID 04 unchanged
    for pid in [4u8,5,0x0a]{assert!(mode09(8,&[0,0,7,0xe8,0x49,6,1,1,2,3,4],pid).is_err());}
}
#[test] fn padded_negative_response_is_reported_not_parsed(){
    for b in [vec![0,0,7,0xe8,3,0x7f,9,0x33],vec![0,0,7,0xe8,0x7f,9,0x33]]{
        for pid in [4u8,6]{assert!(mode09(8,&b,pid).unwrap_err().contains("code 0x33"));}
    }
}
#[test] fn verification_number_verb_sends_one_request_and_cleans_up(){
    let mut m=fixture();setup(&mut m);
    m.replies.extend([(0x20,vec![0]),(8,vec![0,0,7,0xe8,7,0x49,6,1,0xde,0xad,0xbe,0xef])]);cleanup(&mut m);
    assert_eq!(eval_pid(&mut m,Some(6)),Ok(Some("DEADBEEF".into())));
    let sent:Vec<_>=m.writes.iter().filter(|w|w[0]==0x10).collect();
    assert_eq!(sent,[&tx_can(0x7e0,false,&[9,6])]);assert_cleanup(&m);
}
#[test] fn verification_number_verb_never_retries_or_accepts_the_other_parameter(){
    for reply in [None,Some(cid()),Some(vec![0,0,7,0xe8,3,0x7f,9,0x12])]{
        let mut m=fixture();setup(&mut m);m.replies.push_back((0x20,vec![0]));
        m.replies.push_back(reply.map_or((0xff,vec![]),|b|(8,b)));cleanup(&mut m);
        assert!(eval_pid(&mut m,Some(6)).is_err());
        assert_eq!(m.writes.iter().filter(|w|w[0]==0x10).count(),1);assert_cleanup(&m);
    }
}
#[test] fn other_parameters_are_refused_before_the_controller_is_enabled(){
    for pid in [0u8,2,5,0x0a,0x22]{
        let mut m=fixture();assert!(eval_pid(&mut m,Some(pid)).unwrap_err().contains("no ECU request sent"));
        assert_eq!(m.writes.len(),64);assert!(m.writes.iter().all(|w|w[0]!=0x10 && *w!=frame(0x31,&[2,1])));
    }
}
