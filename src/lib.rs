#![cfg_attr(target_os = "none", no_std)]

use core::slice;
use hmac::{Hmac, Mac};
use lowlat_core::envelope::{Cipher, Envelope};
use sha2::Sha256;

const CHALLENGE: usize = 16;

fn handoff_material(key: &[u8], challenge: &[u8], prefix: &[u8]) -> [u8; 36] {
    let mut mac = Hmac::<Sha256>::new_from_slice(key).expect("HMAC accepts arbitrary key sizes");
    mac.update(b"parsec-direct-handoff-v1");
    mac.update(challenge);
    mac.update(prefix);
    let mut material = [0; 36];
    material[..32].copy_from_slice(&mac.finalize().into_bytes());
    material[32..].copy_from_slice(prefix);
    material
}

#[unsafe(no_mangle)]
unsafe extern "C" fn nx_seal(
    key: *const u8,
    prefix: *const u8,
    input: *const u8,
    length: usize,
    output: *mut u8,
    capacity: usize,
) -> usize {
    if !(CHALLENGE..=2048).contains(&length) {
        return 0;
    }
    let input = unsafe { slice::from_raw_parts(input, length) };
    let material = unsafe {
        handoff_material(
            slice::from_raw_parts(key, 32),
            &input[..CHALLENGE],
            slice::from_raw_parts(prefix, 4),
        )
    };
    let Ok(env) = Envelope::from_credential(&material, Cipher::Aes256) else {
        return 0;
    };
    env.seal(1, input, unsafe {
        slice::from_raw_parts_mut(output, capacity)
    })
    .unwrap_or(0)
}

#[cfg(target_os = "none")]
mod horizon {
    extern crate alloc;

    use super::*;
    use alloc::{vec, vec::Vec};
    use core::alloc::{GlobalAlloc, Layout};
    use core::net::{IpAddr, Ipv4Addr, SocketAddr};
    use lowlat_core::{
        DEFAULT_BODY, audio,
        channel::{RecvRing, SlotMeta},
        conn::{Conn, Credentials, Kind},
        control::{self, CONTROL_CHANNEL, Control, op},
        endpoint::Endpoint,
        init::{self, Init},
        send::{SendRing, SendSlot},
        session::{Health, Session},
        video,
    };

    unsafe extern "C" {
        fn abort() -> !;
        fn memalign(alignment: usize, size: usize) -> *mut u8;
        fn free(pointer: *mut u8);
        fn nx_receive(data: *mut u8, capacity: usize, ip: *mut u8, port: *mut u16, ipv6: *mut bool) -> i32;
        fn nx_send(data: *const u8, size: usize, ip: *const u8, port: u16, probe: bool, ipv6: bool) -> i32;
        fn nx_time() -> f64;
        fn nx_output_error(kind: *const u8, length: usize);
        fn nx_running() -> bool;
        fn nx_video_profile() -> u32;
        fn nx_bitrate_profile() -> u32;
        fn nx_adaptive_limit() -> u32;
        fn nx_bitrate_requested(mbps: u32);
        fn hud_update(fps: f64, mbps: f64, rtt: f64, cap: u32, ceiling: u32, missed: u64);
        fn nx_pad_state(body: *mut u8) -> bool;
        fn nx_pad_report(reports: u32);
        fn nx_input_timing(polls: u32, gap_ms: f64, receive_yields: u32);
        fn nx_touch(x: *mut u32, y: *mut u32) -> bool;
        fn nx_touch_report(count: u32);
        fn nx_keyboard(keys: *mut u64) -> u32;
        fn nx_mouse(dx: *mut i32, dy: *mut i32, wheel: *mut i32, buttons: *mut u32);
        fn nx_rumble(low: u32, high: u32);
        fn nx_pause();
        fn nx_stage(stage: u32);
        fn nx_startup_probe(event: u32, value: u32);
        fn nx_media_stall(event: u32);
        fn nx_host_status(opcode: u32, a0: u32, a1: u32, a2: u32, bytes: usize);
        fn nx_input_error(kind: *const u8, length: usize, datagram_len: usize, bud: bool);
        fn nx_udp_diagnostic(received: u32, from_new: u32, verified: u32, rejected: u32);
        fn frame_receive(
            unit: *const u8,
            bytes: usize,
            width: u32,
            height: u32,
            generation: u32,
        ) -> i32;
        fn frame_tick() -> i32;
        fn frame_presented() -> u64;
        fn frame_replaced() -> u64;
        fn frame_reset();
        fn nx_stream_status(
            video: u64,
            audio: u64,
            messages: u64,
            shown: u64,
            video_gap: u32,
            audio_gap: u32,
            recoveries: u32,
        );
        fn nx_transport_status(
            late: u64,
            duplicates: u64,
            outside: u64,
            oversized: u64,
            nacks: u64,
            pending: u32,
            receive_budget_hits: u32,
            input_errors: u32,
            max_loop_ms: f64,
            rtt_ms: f64,
            video_mbps: f64,
        );
        fn sound_receive(packet: *const u8, bytes: usize, expected_samples: u32);
    }

    struct Heap;
    unsafe impl GlobalAlloc for Heap {
        unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
            unsafe { memalign(layout.align().max(8), layout.size()) }
        }
        unsafe fn dealloc(&self, pointer: *mut u8, _: Layout) {
            unsafe { free(pointer) }
        }
    }
    #[global_allocator]
    static HEAP: Heap = Heap;

    #[panic_handler]
    fn panic(_: &core::panic::PanicInfo<'_>) -> ! {
        unsafe { abort() }
    }

    const VIDEO: u8 = 1;
    const AUDIO: u8 = 2;

    fn rx_storage(count: usize) -> (Vec<u8>, Vec<SlotMeta>) {
        (
            vec![0; count * DEFAULT_BODY],
            vec![SlotMeta::default(); count],
        )
    }

    fn media_key(text: &str, cipher: Cipher) -> Option<[u8; 36]> {
        let count = cipher.key_len() + 4;
        let mut material = [0; 36];
        let bytes = text.as_bytes().get(..count * 2)?;
        for (pair, dest) in bytes.chunks_exact(2).zip(material.iter_mut()) {
            let pair = core::str::from_utf8(pair).ok()?;
            *dest = u8::from_str_radix(pair, 16).ok()?;
        }
        Some(material)
    }

    fn start(session: &mut Session<'_>) -> lowlat_core::error::Result<()> {
        let (width, height) = match unsafe { nx_video_profile() } {
            720 => (1280, 720),
            1080 => (1920, 1080),
            _ => (0, 0),
        };
        let declaration = Init {
            version: init::VERSION,
            max_width: if width == 0 { 1920 } else { width },
            max_height: if height == 0 { 1080 } else { height },
            flags: 0,
            resolution_x: width,
            resolution_y: height,
            media_container: 0,
            refresh_rate: 60,
            channels: 2,
            channel_mask: 3,
            caches_cursor: false,
            raw_audio: false,
            video_protocol_version: 1,
        };
        let mut body = [0; 512];
        let length = init::encode(&mut body, &declaration)?;
        let messages = [
            Control {
                opcode: op::INIT,
                a0: length as u32,
                a1: 0,
                a2: 0,
                body: &body[..length],
            },
            Control {
                opcode: op::DIAGNOSTICS,
                a0: 0,
                a1: 0,
                a2: 0,
                body: &[],
            },
            Control {
                opcode: op::ENCODER_CONFIG,
                a0: 2,
                a1: 0,
                a2: 0,
                body: &[],
            },
            Control {
                opcode: op::ENCODER_CONFIG,
                a0: 1,
                a1: 0,
                a2: 0,
                body: &[],
            },
        ];
        for packet in messages {
            let mut header = [0; control::CONTROL_HEADER_LEN];
            control::encode_header(&mut header, &packet)?;
            session.send_message(CONTROL_CHANNEL, &header, packet.body)?;
        }
        Ok(())
    }

    fn request_keyframe(session: &mut Session<'_>) -> lowlat_core::error::Result<()> {
        let packet = Control {
            opcode: op::ENCODER_CONFIG,
            a0: 0,
            a1: 0,
            a2: 1,
            body: &[],
        };
        let mut header = [0; control::CONTROL_HEADER_LEN];
        control::encode_header(&mut header, &packet)?;
        session.send_message(CONTROL_CHANNEL, &header, packet.body)?;
        Ok(())
    }

    fn queue_pad(session: &mut Session<'_>, body: Option<&[u8; 15]>) -> bool {
        // For pad slot zero, all three argument fields are zero on both opcodes.
        let (opcode, body): (u8, &[u8]) = match body {
            Some(state) => (op::GAMEPAD_STATE, state),
            None => (op::GAMEPAD_UNPLUG, &[]),
        };
        let packet = Control {
            opcode,
            a0: 0,
            a1: 0,
            a2: 0,
            body,
        };
        let mut header = [0; control::CONTROL_HEADER_LEN];
        control::encode_header(&mut header, &packet).is_ok()
            && session.send_message(CONTROL_CHANNEL, &header, body).is_ok()
    }

    fn queue_input(session: &mut Session<'_>, opcode: u8, a0: u32, a1: u32, a2: u32) -> bool {
        let packet = Control {
            opcode,
            a0,
            a1,
            a2,
            body: &[],
        };
        let mut header = [0; control::CONTROL_HEADER_LEN];
        control::encode_header(&mut header, &packet).is_ok()
            && session.send_message(CONTROL_CHANNEL, &header, &[]).is_ok()
    }

    fn poll_keyboard(session: &mut Session<'_>, sent: &mut [u64; 4]) {
        let mut current = [0; 4];
        let mods = unsafe { nx_keyboard(current.as_mut_ptr()) };
        let mut budget = 8;
        // Ordinary releases before modifier changes, then new ordinary presses.
        for (range, press) in [
            (4..224, false),
            (224..232, false),
            (224..232, true),
            (4..224, true),
        ] {
            for code in range {
                let index = code / 64;
                let mask = 1u64 << (code % 64);
                let before = sent[index] & mask != 0;
                let after = current[index] & mask != 0;
                if before == after || after != press {
                    continue;
                }
                if budget == 0
                    || (press
                        && !session
                            .send_pressure(CONTROL_CHANNEL)
                            .is_some_and(|p| p.window < 8))
                    || !queue_input(session, op::KEYBOARD, code as u32, mods, u32::from(press))
                {
                    return;
                }
                sent[index] ^= mask;
                budget -= 1;
            }
        }
    }

    fn flush_output(endpoint: &mut Endpoint<'_, Session<'_>>, now: f64, output: &mut [u8]) -> bool {
        for _ in 0..128 {
            let Some(next) = endpoint.get_output(now, output) else {
                break;
            };
            let packet = match next {
                Ok(packet) => packet,
                Err(error) => {
                    let kind = error.as_str();
                    unsafe { nx_output_error(kind.as_ptr(), kind.len()) };
                    return false;
                }
            };
            let probe = matches!(packet.ttl, lowlat_core::conn::Ttl::Probe);
            let sent = match packet.to {
                SocketAddr::V4(to) => unsafe {
                    nx_send(output.as_ptr(), packet.len, to.ip().octets().as_ptr(), to.port(), probe, false)
                },
                SocketAddr::V6(to) => unsafe {
                    nx_send(output.as_ptr(), packet.len, to.ip().octets().as_ptr(), to.port(), probe, true)
                },
            };
            if sent < 0 || (sent > 0 && endpoint.path() == Some(packet.to)) {
                return false;
            }
        }
        true
    }

    fn request_bitrate(session: &mut Session<'_>, mbps: u32) -> bool {
        const PREFIX: &[u8] = b"{\"video\":[{\"encoderMaxBitrate\":";
        const SUFFIX: &[u8] = b"}]}\0";
        let mut body = [0; 64];
        let mut len = PREFIX.len();
        body[..len].copy_from_slice(PREFIX);
        if mbps >= 10 {
            body[len] = b'0' + (mbps / 10) as u8;
            len += 1;
        }
        body[len] = b'0' + (mbps % 10) as u8;
        len += 1;
        body[len..len + SUFFIX.len()].copy_from_slice(SUFFIX);
        len += SUFFIX.len();
        let packet = Control {
            opcode: op::USER_DATA,
            a0: len as u32,
            a1: 11,
            a2: 0,
            body: &body[..len],
        };
        let mut header = [0; control::CONTROL_HEADER_LEN];
        control::encode_header(&mut header, &packet).is_ok()
            && session
                .send_message(CONTROL_CHANNEL, &header, packet.body)
                .is_ok()
    }

    fn recovery_picture(fragment: &[u8]) -> bool {
        use lowlat_core::message::{LENGTH_PREFIX_LEN, parse_length_prefix};
        let Ok(length) = parse_length_prefix(fragment) else {
            return false;
        };
        let unit = &fragment[LENGTH_PREFIX_LEN..];
        if (length as usize) < unit.len() || (length as usize) > video_body_capacity() {
            return false;
        }
        let Ok(header) = video::parse(unit) else {
            return false;
        };
        !header.metadata
            && header.codec == video::Codec::H264
            && !header.ten_bit
            && (1..=1920).contains(&header.width)
            && (1..=1080).contains(&header.height)
            && video::is_keyframe(unit, video::Codec::H264)
    }

    fn recovery_audio(fragment: &[u8]) -> bool {
        use lowlat_core::message::{LENGTH_PREFIX_LEN, parse_length_prefix};
        let Ok(length) = parse_length_prefix(fragment) else {
            return false;
        };
        let unit = &fragment[LENGTH_PREFIX_LEN..];
        length as usize == unit.len()
            && (16..=1290).contains(&unit.len())
            && audio::parse(unit).is_ok_and(|h| {
                h.channels == 2
                    && h.rate == audio::SAMPLE_RATE
                    && h.codec == audio::Codec::Opus
                    && (1..=5760).contains(&h.samples)
                    && (h.mask == 0 || h.mask == audio::STEREO_MASK)
            })
    }

    fn run(config: &str, local: Ipv4Addr, seed: [u8; 16]) -> Option<i32> {
        let mut parts = config.split_ascii_whitespace();
        let peers = parts.next()?;
        let ours = (parts.next()?, parts.next()?);
        let theirs = (parts.next()?, parts.next()?);
        let cipher = match parts.next()? {
            "128" => Cipher::Aes128,
            "256" => Cipher::Aes256,
            _ => return None,
        };
        let material = media_key(parts.next()?, cipher)?;
        let envelope = Envelope::from_credential(&material, cipher).ok()?;
        let mut conn = Conn::new(
            Credentials {
                local_ufrag: ours.0,
                local_pwd: ours.1,
                remote_ufrag: theirs.0,
                remote_pwd: theirs.1,
            },
            seed,
            0.0,
        );
        let mut candidates = Vec::new();
        for peer in peers.split(',').take(lowlat_core::conn::MAX_CANDIDATES) {
            let (kind, address) = match peer.split_once('@') {
                Some(("r", address)) => (Kind::Reflexive, address),
                Some(("w", address)) => (Kind::Wan, address),
                None => (Kind::Direct, peer),
                _ => return None,
            };
            let peer: SocketAddr = address.parse().ok()?;
            conn.add_candidate(peer, kind).ok()?;
            candidates.push(peer);
        }
        conn.set_peer_ready();

        let (mut video_body, mut video_meta) = rx_storage(4000);
        let (mut audio_body, mut audio_meta) = rx_storage(256);
        let (mut ctrl_body, mut ctrl_meta) = rx_storage(1024);
        let mut send_body = vec![0; 256 * DEFAULT_BODY];
        let mut send_meta = vec![SendSlot::default(); 256];
        let mut session = Session::new(envelope, 1, 0.0);
        for (channel, storage, meta) in [
            (VIDEO, &mut video_body, &mut video_meta),
            (AUDIO, &mut audio_body, &mut audio_meta),
            (CONTROL_CHANNEL, &mut ctrl_body, &mut ctrl_meta),
        ] {
            session
                .attach_recv(channel, RecvRing::new(storage, meta, DEFAULT_BODY).ok()?)
                .ok()?;
        }
        session
            .attach_send(
                CONTROL_CHANNEL,
                SendRing::new(
                    &mut send_body,
                    &mut send_meta,
                    DEFAULT_BODY,
                    CONTROL_CHANNEL,
                )
                .ok()?,
            )
            .ok()?;

        let mut endpoint = Endpoint::new(conn, session);
        let mut input = [0; 2048];
        let mut output = [0; 2048];
        let mut scratch = [0; 2048];
        let mut frame = vec![0; video_body_capacity()];
        let mut misc = vec![0; 256 * 1024];
        let epoch = unsafe { nx_time() };
        let mut prior_presented = 0u64;
        let mut requested_rate = 0u32;
        let mut clean_intervals = 0;
        let mut prior_nacks = 0;
        let mut prior_recoveries = 0;
        let mut prior_video = 0;
        let mut prior_late = 0;
        let mut best_rtt = f64::MAX;
        let mut started = false;
        let mut previous_pad = None;
        let mut next_pad = 0.0;
        let mut pad_polls = 0u32;
        let mut pad_gap_ms = 0.0f64;
        let mut receive_yields = 0u32;
        let mut next_touch = 0.0;
        let mut keys_sent = [0; 4];
        let mut pointer_buttons = 0u32;
        let mut mouse_motion = (0i32, 0i32, 0i32);
        const MOUSE_BUTTONS: [u32; 5] = [1, 3, 2, 5, 4];
        let mut pointer_at = None;
        let mut touch_count = 0u32;
        let mut pad_reports = 0u32;
        let mut shown = false;
        let mut last_request = -1000.0;
        let mut startup_deadline = None;
        let mut startup_logged_controls = 0;
        let mut logged_zero_disconnect = false;
        let mut gap_since = None;
        let mut audio_gap_since = None;
        let mut last_recovery = -300.0;
        let mut last_audio_recovery = -300.0;
        let mut last_status = 0.0;
        let mut media_check = 0.0;
        let mut last_media = None;
        let mut stall_recovery = false;
        let mut previous_loop = 0.0;
        let mut max_loop_ms = 0.0f64;
        let mut full_batches = 0u32;
        let mut input_errors = 0u32;
        let mut video_bytes = 0u64;

        let mut messages = 0u64;
        let mut recoveries = 0u32;
        let mut exit_status = 0;
        let mut udp_received = 0u32;
        let mut udp_from_new = 0u32;
        let mut udp_verified = 0u32;
        let mut udp_rejected = 0u32;
        let mut logged_input_errors = 0u32;
        unsafe { nx_stage(1) };
        while unsafe { nx_running() } {
            let now = unsafe { nx_time() } - epoch;
            if !shown && now > 25_000.0 {
                unsafe { nx_udp_diagnostic(udp_received, udp_from_new, udp_verified, udp_rejected) };
                exit_status = if started { 5 } else { 4 };
                break;
            }
            max_loop_ms = max_loop_ms.max(now - previous_loop);
            previous_loop = now;
            endpoint.woke(now);
            if started && now >= next_pad {
                if next_pad > 0.0 {
                    pad_gap_ms = pad_gap_ms.max(now - (next_pad - 4.0));
                }
                pad_polls += 1;
                next_pad = now + 4.0;
                let mut state = [0; 15];
                let current = unsafe { nx_pad_state(state.as_mut_ptr()) }.then_some(state);
                let session = endpoint.session();
                if current != previous_pad
                    && session
                        .send_pressure(CONTROL_CHANNEL)
                        .is_some_and(|p| p.window < 8)
                    && queue_pad(session, current.as_ref())
                {
                    previous_pad = current;
                    pad_reports += 1;
                    if pad_reports == 1 {
                        unsafe { nx_pad_report(pad_reports) };
                    }
                    // Submit a changed pad state before other work in this tick.
                    if !flush_output(&mut endpoint, now, &mut output) {
                        return Some(7);
                    }
                }
            }
            for index in 0..128 {
                // Keep a video burst from monopolizing a turn of the input loop.
                if started && index != 0 && index % 16 == 0 &&
                    unsafe { nx_time() } - epoch - now >= 2.0
                {
                    receive_yields += 1;
                    break;
                }
                let mut ip = [0; 16];
                let mut ipv6 = false;
                let mut port = 0;
                let size = unsafe {
                    nx_receive(input.as_mut_ptr(), input.len(), ip.as_mut_ptr(), &mut port, &mut ipv6)
                };
                if size < 0 {
                    return Some(6);
                }
                if size == 0 {
                    break;
                }
                if index == 127 {
                    full_batches += 1;
                }
                let source = if ipv6 {
                    IpAddr::V6(core::net::Ipv6Addr::from(ip))
                } else {
                    IpAddr::V4(Ipv4Addr::new(ip[0], ip[1], ip[2], ip[3]))
                };
                let from = SocketAddr::new(source, port);
                if !started {
                    udp_received += 1;
                }
                if !candidates.contains(&from) && endpoint.path() != Some(from) {
                    use lowlat_core::stun::{Message, Method};
                    if !started {
                        udp_from_new += 1;
                    }
                    // Only an authenticated connectivity check can admit a new source.
                    let authenticated = Message::parse(&input[..size as usize])
                        .is_ok_and(|check| check.method() == Method::BindingRequest && check.verify(ours.1));
                    if !authenticated {
                        continue;
                    }
                    if !started {
                        udp_verified += 1;
                    }
                    if candidates.len() < lowlat_core::conn::MAX_CANDIDATES {
                        candidates.push(from);
                    }
                }
                if let Err(error) = endpoint
                    .process_input(
                        &input[..size as usize],
                        from,
                        if ipv6 { None } else { Some(IpAddr::V4(local)) },
                        now,
                        &mut scratch,
                    )
                {
                    input_errors += 1;
                    if logged_input_errors < 5 {
                        let kind = error.as_str();
                        let bud = input[..size as usize].starts_with(&lowlat_core::envelope::MAGIC);
                        unsafe { nx_input_error(kind.as_ptr(), kind.len(), size as usize, bud) };
                        logged_input_errors += 1;
                    }
                    if !started {
                        udp_rejected += 1;
                    }
                }
            }
            endpoint.poll(now);
            let ended =
                started && matches!(endpoint.health(now), Health::Dead | Health::Undeliverable);
            if started && (ended || now - last_status >= 2000.0) {
                let session = endpoint.session();
                let video_counts = session.recv_arrivals(VIDEO).unwrap_or_default();
                let video = video_counts.fragments;
                let drops = session.recv_drops(VIDEO).unwrap_or_default();
                let audio = session.recv_arrivals(AUDIO).map_or(0, |a| a.fragments);
                let bitrate_mode = unsafe { nx_bitrate_profile() };
                if shown && !ended && bitrate_mode != 0 {
                    let rtt = session.srtt_ms();
                    if rtt > 0.0 {
                        best_rtt = best_rtt.min(rtt);
                    }
                    let nacks = session.nacks_sent(VIDEO);
                    let newly_late = video_counts.late.saturating_sub(prior_late);
                    let newly_received = video.saturating_sub(prior_video);
                    let congested = session.has_gap(VIDEO)
                        || nacks > prior_nacks
                        || recoveries > prior_recoveries
                        || newly_late >= 10
                        || rtt > best_rtt + 25.0;
                    let ceiling = unsafe { nx_adaptive_limit() };
                    let target = if bitrate_mode != 1 {
                        bitrate_mode
                    } else if requested_rate == 0 {
                        12.min(ceiling)
                    } else if requested_rate > ceiling {
                        clean_intervals = 0;
                        ceiling
                    } else if congested {
                        clean_intervals = 0;
                        (requested_rate * 3 / 4).max(6)
                    } else if newly_received > 50 {
                        clean_intervals += 1;
                        if clean_intervals >= 3 {
                            clean_intervals = 0;
                            (requested_rate + 3).min(ceiling)
                        } else {
                            requested_rate
                        }
                    } else {
                        clean_intervals = 0;
                        requested_rate
                    };
                    if target != requested_rate && request_bitrate(session, target) {
                        requested_rate = target;
                        unsafe { nx_bitrate_requested(target) };
                    }
                    prior_nacks = nacks;
                    prior_recoveries = recoveries;
                    prior_video = video;
                    prior_late = video_counts.late;
                }
                let presented = unsafe { frame_presented() };
                let interval = (now - last_status).max(1.0);
                unsafe {
                    hud_update(
                        presented.saturating_sub(prior_presented) as f64 * 1000.0 / interval,
                        video_bytes as f64 * 0.008 / interval,
                        session.srtt_ms(),
                        requested_rate,
                        if bitrate_mode == 1 { nx_adaptive_limit() } else { 0 },
                        frame_replaced(),
                    );
                    nx_stream_status(
                        video,
                        audio,
                        messages,
                        presented,
                        u32::from(session.has_gap(VIDEO)),
                        u32::from(session.has_gap(AUDIO)),
                        recoveries,
                    );
                    nx_transport_status(
                        video_counts.late,
                        drops.duplicate,
                        drops.out_of_window,
                        drops.too_large,
                        session.nacks_sent(VIDEO),
                        session.pending_messages(VIDEO),
                        full_batches,
                        input_errors,
                        max_loop_ms,
                        session.srtt_ms(),
                        video_bytes as f64 * 0.008 / (now - last_status).max(1.0),
                    );
                }
                unsafe { nx_input_timing(pad_polls, pad_gap_ms, receive_yields) };
                pad_polls = 0;
                pad_gap_ms = 0.0;
                receive_yields = 0;
                full_batches = 0;
                input_errors = 0;
                video_bytes = 0;
                max_loop_ms = 0.0;
                last_status = now;
                prior_presented = presented;
            }
            if ended {
                exit_status = 10;
                break;
            }
            if shown && now >= media_check {
                media_check = now + 250.0;
                let session = endpoint.session();
                let arrivals = (
                    session.recv_arrivals(VIDEO).map_or(0, |a| a.fragments),
                    session.recv_arrivals(AUDIO).map_or(0, |a| a.fragments),
                );
                match last_media {
                    Some((previous, since)) if previous == arrivals => {
                        if now - since >= 6000.0 {
                            unsafe { nx_media_stall(2) };
                            exit_status = 12;
                            break;
                        }
                        if now - since >= 1500.0 && !stall_recovery && request_keyframe(session).is_ok() {
                            unsafe { nx_media_stall(0) };
                            stall_recovery = true;
                            last_request = now;
                        }
                    }
                    _ => {
                        if stall_recovery {
                            unsafe { nx_media_stall(1) };
                        }
                        stall_recovery = false;
                        last_media = Some((arrivals, now));
                    }
                }
            }
            if !started && endpoint.path().is_some() {
                start(endpoint.session()).ok()?;
                startup_deadline = Some(now + 3000.0);
                unsafe { nx_startup_probe(0, nx_video_profile()) };
                started = true;
                unsafe {
                    nx_udp_diagnostic(udp_received, udp_from_new, udp_verified, udp_rejected);
                    nx_stage(2);
                }
            }
            if startup_deadline.is_some_and(|deadline| now >= deadline) {
                startup_deadline = None;
                let session = endpoint.session();
                if session.recv_arrivals(VIDEO).is_some_and(|arrivals| arrivals.fragments == 0) {
                    let queued = session.send_pressure(CONTROL_CHANNEL).map_or(0, |p| p.window);
                    unsafe { nx_startup_probe(1, queued as u32) };
                    if request_keyframe(session).is_ok() {
                        unsafe { nx_startup_probe(2, 0) };
                        last_request = now;
                    }
                }
            }
            if shown && now >= next_touch {
                next_touch = now + 4.0;
                let mut x = 0;
                let mut y = 0;
                let touching = unsafe { nx_touch(&mut x, &mut y) };
                let (mut dx, mut dy, mut wheel, mut desired) = (0, 0, 0, 0);
                unsafe { nx_mouse(&mut dx, &mut dy, &mut wheel, &mut desired) };
                mouse_motion.0 = (mouse_motion.0 + dx).clamp(-4096, 4096);
                mouse_motion.1 = (mouse_motion.1 + dy).clamp(-4096, 4096);
                mouse_motion.2 = (mouse_motion.2 + wheel).clamp(-64, 64);
                let session = endpoint.session();
                let room = session
                    .send_pressure(CONTROL_CHANNEL)
                    .is_some_and(|p| p.window < 8);
                if touching {
                    if room
                        && pointer_at != Some((x, y))
                        && queue_input(session, op::MOUSE_MOTION, 0, x, y)
                    {
                        pointer_at = Some((x, y));
                    }
                    if pointer_at == Some((x, y)) || pointer_buttons & 1 != 0 {
                        desired |= 1;
                    }
                    mouse_motion.0 = 0;
                    mouse_motion.1 = 0;
                } else {
                    pointer_at = None;
                    if room
                        && (mouse_motion.0 != 0 || mouse_motion.1 != 0)
                        && queue_input(
                            session,
                            op::MOUSE_MOTION,
                            1,
                            mouse_motion.0 as u32,
                            mouse_motion.1 as u32,
                        )
                    {
                        mouse_motion.0 = 0;
                        mouse_motion.1 = 0;
                    }
                }
                if room
                    && mouse_motion.2 != 0
                    && queue_input(
                        session,
                        op::MOUSE_WHEEL,
                        0,
                        (mouse_motion.2 * 120) as u32,
                        0,
                    )
                {
                    mouse_motion.2 = 0;
                }
                for (bit, button) in MOUSE_BUTTONS.into_iter().enumerate() {
                    let mask = 1 << bit;
                    let pressed = desired & mask != 0;
                    if (pointer_buttons ^ desired) & mask != 0
                        && (room || !pressed)
                        && queue_input(session, op::MOUSE_BUTTON, button, u32::from(pressed), 0)
                    {
                        pointer_buttons ^= mask;
                        if bit == 0 && pressed && touching {
                            touch_count += 1;
                        }
                    }
                }
                poll_keyboard(session, &mut keys_sent);
            }
            if !flush_output(&mut endpoint, now, &mut output) {
                return Some(7);
            }
            let mut rumble = None;
            for _ in 0..16 {
                let Some(Ok(length)) = endpoint.session().take_message(CONTROL_CHANNEL, &mut misc)
                else {
                    break;
                };
                if let Ok(message) = control::parse(&misc[..length]) {
                    if !shown && startup_logged_controls < 12 {
                        unsafe { nx_startup_probe(3, u32::from(message.opcode)) };
                        startup_logged_controls += 1;
                    }
                    if message.opcode == op::DISCONNECT {
                        if message.a0 != 0 || !logged_zero_disconnect {
                            unsafe {
                                nx_host_status(u32::from(message.opcode), message.a0,
                                               message.a1, message.a2, message.body.len());
                            }
                        }
                        if message.a0 != 0 {
                            // Give the control channel a turn to send its acknowledgement.
                            let _ = flush_output(&mut endpoint, now, &mut output);
                            return Some(11);
                        }
                        logged_zero_disconnect = true;
                    } else if matches!(message.opcode, op::STREAM_ENDED | op::BLOCKED) {
                        unsafe {
                            nx_host_status(u32::from(message.opcode), message.a0, message.a1,
                                           message.a2, message.body.len());
                        }
                    }
                    if message.opcode == op::RUMBLE && message.a0 == 0 {
                        rumble = Some((message.a1 & 0xff, message.a2 & 0xff));
                    }
                }
            }
            if let Some((low, high)) = rumble {
                unsafe { nx_rumble(low, high) };
            }
            let mut audio_damaged = false;
            for _ in 0..8 {
                let length = match endpoint.session().take_message(AUDIO, &mut misc) {
                    Some(Ok(length)) => length,
                    Some(Err(_)) => {
                        audio_damaged = true;
                        break;
                    }
                    None => break,
                };
                let unit = &misc[..length];
                if let Ok(header) = audio::parse(unit) {
                    if header.codec == audio::Codec::Opus
                        && header.channels == 2
                        && header.rate == audio::SAMPLE_RATE
                        && (header.mask == audio::STEREO_MASK || header.mask == 0)
                    {
                        let data = &unit[audio::AUDIO_HEADER_LEN..];
                        unsafe { sound_receive(data.as_ptr(), data.len(), header.samples) };
                    }
                }
            }
            if audio_damaged || endpoint.session().has_gap(AUDIO) {
                let since = *audio_gap_since.get_or_insert(now);
                if now - since >= 200.0 && now - last_audio_recovery >= 250.0 {
                    last_audio_recovery = now;
                    if endpoint
                        .session()
                        .recover_message(AUDIO, recovery_audio)
                        .is_some()
                    {
                        audio_gap_since = None;
                        recoveries += 1;
                    }
                }
            } else {
                audio_gap_since = None;
            }
            let tick = unsafe { frame_tick() };
            if tick < 0 {
                return Some(9);
            }
            shown |= unsafe { frame_presented() } != 0;
            let mut need_keyframe = tick == 2;
            let mut video_message = endpoint.session().take_message(VIDEO, &mut frame);
            let damaged = matches!(video_message, Some(Err(_)));
            if damaged || endpoint.session().has_gap(VIDEO) {
                let since = *gap_since.get_or_insert(now);
                if now - since >= 300.0 && now - last_recovery >= 250.0 {
                    last_recovery = now;
                    need_keyframe = true;
                    if endpoint
                        .session()
                        .recover_message(VIDEO, recovery_picture)
                        .is_some()
                    {
                        unsafe { frame_reset() };
                        video_message = None;
                        gap_since = None;
                        recoveries += 1;
                    }
                }
            } else {
                gap_since = None;
            }
            // Keep the socket serviced while decoding and presenting.
            if let Some(Ok(length)) = video_message {
                messages += 1;
                video_bytes += length as u64;
                let unit = &frame[..length];
                if let Ok(header) = video::parse(unit) {
                    if !header.metadata && header.codec == video::Codec::H264 && !header.ten_bit {
                        let body = &unit[video::VIDEO_HEADER_LEN..];
                        let outcome = unsafe {
                            frame_receive(
                                body.as_ptr(),
                                body.len(),
                                header.width.into(),
                                header.height.into(),
                                header.frame_id,
                            )
                        };
                        if outcome < 0 {
                            return Some(9);
                        }
                        need_keyframe |= outcome > 0;
                        if outcome == 0 {
                            // Submission can release the previous picture. Pick it up
                            // before sleeping or beginning another network turn.
                            let after_submit = unsafe { frame_tick() };
                            if after_submit < 0 {
                                return Some(9);
                            }
                            need_keyframe |= after_submit == 2;
                        }
                    }
                }
            }
            if started && need_keyframe && now - last_request >= 1000.0 {
                let _ = request_keyframe(endpoint.session());
                last_request = now;
            }
            unsafe { nx_pause() };
        }
        for (bit, button) in MOUSE_BUTTONS.into_iter().enumerate() {
            if pointer_buttons & (1 << bit) != 0 {
                let _ = queue_input(endpoint.session(), op::MOUSE_BUTTON, button, 0, 0);
            }
        }
        if previous_pad.is_some() {
            let _ = queue_pad(endpoint.session(), None);
        }
        let had_keys = keys_sent.iter().any(|&part| part != 0);
        if had_keys {
            let _ = queue_input(endpoint.session(), op::RELEASE, 0, 0, 0);
        }
        if started && queue_input(endpoint.session(), op::DISCONNECT, 0, 0, 0) {
            // Give the reliable control channel time to send the departure.
            let deadline = unsafe { nx_time() } + 200.0;
            while unsafe { nx_time() } < deadline {
                let now = unsafe { nx_time() } - epoch;
                endpoint.poll(now);
                if !flush_output(&mut endpoint, now, &mut output) {
                    break;
                }
                unsafe { nx_pause() };
            }
        } else if pointer_buttons != 0 || previous_pad.is_some() || had_keys {
            let now = unsafe { nx_time() } - epoch;
            let _ = flush_output(&mut endpoint, now, &mut output);
        }
        unsafe {
            nx_pad_report(pad_reports);
            nx_touch_report(touch_count);
        }
        Some(exit_status)
    }

    const fn video_body_capacity() -> usize {
        4000 * DEFAULT_BODY
    }

    #[unsafe(no_mangle)]
    unsafe extern "C" fn nx_run_native(config: *const u8, length: usize, local: *const u8, seed: *const u8) -> i32 {
        let (config, local, seed) = unsafe {
            (slice::from_raw_parts(config, length), *(local as *const [u8; 4]), *(seed as *const [u8; 16]))
        };
        let Ok(config) = core::str::from_utf8(config) else {
            return 3;
        };
        run(config, local.into(), seed).unwrap_or(3)
    }

    #[unsafe(no_mangle)]
    unsafe extern "C" fn nx_make_mapping_probe(
        out: *mut u8,
        capacity: usize,
        local: *const core::ffi::c_char,
        remote: *const core::ffi::c_char,
        password: *const core::ffi::c_char,
        random: *const u8,
    ) -> usize {
        use core::ffi::CStr;
        use lowlat_core::stun::{TransactionId, encode_binding_request};
        let (Ok(local), Ok(remote), Ok(password)) = (unsafe {
            (CStr::from_ptr(local).to_str(), CStr::from_ptr(remote).to_str(),
             CStr::from_ptr(password).to_str())
        }) else { return 0 };
        let tid = TransactionId(unsafe { *(random as *const [u8; 12]) });
        let tie = unsafe { *(random.add(12) as *const [u8; 8]) };
        encode_binding_request(unsafe { slice::from_raw_parts_mut(out, capacity) },
                               tid, local, remote, tie, password).unwrap_or(0)
    }

    #[unsafe(no_mangle)]
    unsafe extern "C" fn nx_stun_mapped(packet: *const u8, length: usize, tid: *const u8, ip: *mut u8, port: *mut u16) -> bool {
        use lowlat_core::stun::{Message, Method};
        let packet = unsafe { slice::from_raw_parts(packet, length) };
        let Ok(reply) = Message::parse(packet) else { return false };
        if reply.method() != Method::BindingSuccess || reply.transaction_id().0 != unsafe { *(tid as *const [u8; 12]) } {
            return false;
        }
        let Some(SocketAddr::V4(mapped)) = reply.mapped_address() else { return false };
        unsafe {
            core::ptr::copy_nonoverlapping(mapped.ip().octets().as_ptr(), ip, 4);
            *port = mapped.port();
        }
        mapped.port() != 0
    }

    #[unsafe(no_mangle)]
    unsafe extern "C" fn nx_run(
        key: *const u8,
        prefix: *const u8,
        challenge: *const u8,
        sealed: *const u8,
        length: usize,
        local: *const u8,
        seed: *const u8,
    ) -> i32 {
        if length > 2048 {
            return 1;
        }
        let (challenge, sealed, local, seed) = unsafe {
            (
                slice::from_raw_parts(challenge, CHALLENGE),
                slice::from_raw_parts(sealed, length),
                *(local as *const [u8; 4]),
                *(seed as *const [u8; 16]),
            )
        };
        let material = unsafe {
            handoff_material(
                slice::from_raw_parts(key, 32),
                challenge,
                slice::from_raw_parts(prefix, 4),
            )
        };
        let Ok(envelope) = Envelope::from_credential(&material, Cipher::Aes256) else {
            return 1;
        };
        let mut clear = [0; 2048];
        let Ok(opened) = envelope.open(sealed, &mut clear) else {
            return 2;
        };
        let Some((echo, config)) = opened.cleartext.split_at_checked(CHALLENGE) else {
            return 2;
        };
        if echo != challenge {
            return 2;
        }
        let Ok(config) = core::str::from_utf8(config) else {
            return 3;
        };
        run(config, local.into(), seed).unwrap_or(3)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn handoff_authenticates_only_for_the_matching_challenge() {
        let key = [9; 32];
        let prefix = [7; 4];
        let message = b"0123456789abcdefconfig";
        let mut sealed = [0; 128];
        let size = unsafe {
            nx_seal(
                key.as_ptr(),
                prefix.as_ptr(),
                message.as_ptr(),
                message.len(),
                sealed.as_mut_ptr(),
                sealed.len(),
            )
        };
        let mut output = [0; 128];
        let good = handoff_material(&key, &message[..16], &prefix);
        let envelope = Envelope::from_credential(&good, Cipher::Aes256).unwrap();
        assert_eq!(
            envelope
                .open(&sealed[..size], &mut output)
                .unwrap()
                .cleartext,
            message
        );
        let bad = handoff_material(&key, &[0; 16], &prefix);
        let other = Envelope::from_credential(&bad, Cipher::Aes256).unwrap();
        assert!(other.open(&sealed[..size], &mut output).is_err());
    }
}
