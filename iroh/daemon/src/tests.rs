use super::*;
use std::{io::ErrorKind, net::UdpSocket};
use tokio::net::{TcpListener, TcpSocket};

const BANNER: &[u8] = b"SSH-2.0-n2t_test\r\n";

#[test]
fn ssh_address_marker() -> Result<()> {
    let dir = tempfile::tempdir()?;
    for (addr, expected) in [
        ("127.0.0.1:2222", "2222\n"),
        ("127.0.0.2:22", "127.0.0.2:22\n"),
        ("[::1]:65535", "[::1]:65535\n"),
        ("[::1%3]:22", "[::1%3]:22\n"),
    ] {
        save_ssh_addr(dir.path(), addr.parse()?)?;
        assert_eq!(
            fs::read_to_string(dir.path().join("iroh.enabled"))?,
            expected
        );
    }
    Ok(())
}

#[test]
fn dial_arguments() -> Result<()> {
    let id = SecretKey::generate().public();
    let text = id.to_z32();
    let parse = |args: &[&str]| Dial::parse(args.iter().map(|s| s.to_string()));
    let dial = parse(&[&text])?;
    assert_eq!(dial.remote.id, id);
    assert!(dial.lan.is_empty());
    assert_eq!(dial.lan_timeout, Duration::from_millis(250));
    assert_eq!(dial.selector, None);
    let dial = parse(&[&text, "--lan-timeout-ms", "42", "--lan", "desk.local:22"])?;
    assert_eq!(dial.lan, [("desk.local".into(), 22)]);
    assert_eq!(dial.lan_timeout, Duration::from_millis(42));
    parse(&[&text, "--lan", "[::1]:22"])?;
    let scoped = parse(&[&text, "--lan", "[fe80::1%eth0]:22", "--lan", "desk:2222"])?;
    assert_eq!(
        scoped.lan,
        [("fe80::1%eth0".into(), 22), ("desk".into(), 2222)]
    );
    let hex = "ab".repeat(32);
    let enroll = parse(&[&text, "--enroll-selector", &hex])?;
    assert_eq!(enroll.selector, Some([0xab; 32]));
    assert!(parse(&[]).is_err());
    for bad in [
        text.to_uppercase(),
        text[..51].into(),
        format!("{}b", &text[..51]),
        id.to_string(),
    ] {
        assert!(parse(&[&bad, "--lan", "localhost:22"]).is_err());
    }
    for bad in [
        "",
        ":22",
        "host",
        "host:",
        "host:0",
        "host:65536",
        "host:+1",
        "a b:22",
        "a:22:23",
        "[fe80::1%]:22",
        "[fe80::1%bad/zone]:22",
        "[fe80::1%3%eth0]:22",
    ] {
        assert!(parse(&[&text, "--lan", bad]).is_err());
    }
    for bad in ["", "0", "-1", "+1", "1.5", "18446744073709551616"] {
        assert!(parse(&[&text, "--lan", "host:22", "--lan-timeout-ms", bad]).is_err());
    }
    for bad in [
        hex.to_uppercase(),
        hex[..63].into(),
        "gg".repeat(32),
        format!("{hex}0"),
    ] {
        assert!(parse(&[&text, "--enroll-selector", &bad]).is_err());
    }
    for flag in ["--lan", "--enroll-selector", "--lan-timeout-ms"] {
        assert!(parse(&[&text, flag]).is_err());
    }
    assert!(parse(&[&text, "--token", &hex]).is_err());
    assert!(parse(&[&text, "--lan", "a:1", "--lan", "b:0"]).is_err());
    assert!(parse(&[&text, "--lan-timeout-ms", "1", "--lan-timeout-ms", "2"]).is_err());
    assert!(parse(&[&text, "--enroll-selector", &hex, "--lan", "host:22"]).is_err());
    Ok(())
}

#[tokio::test]
async fn dial_first_reachable_lan_and_remote_eof() -> Result<()> {
    let refused = TcpSocket::new_v4()?;
    refused.bind("127.0.0.1:0".parse()?)?;
    let listener = TcpListener::bind("127.0.0.1:0").await?;
    let unused = TcpListener::bind("127.0.0.1:0").await?;
    let dial = Dial::parse(
        [
            SecretKey::generate().public().to_z32(),
            "--lan".into(),
            refused.local_addr()?.to_string(),
            "--lan".into(),
            listener.local_addr()?.to_string(),
            "--lan".into(),
            unused.local_addr()?.to_string(),
        ]
        .into_iter(),
    )?;
    let (mut local, proxy) = io::duplex(64);
    let (input, output) = io::split(proxy);
    let run = dial.run(input, output, async { panic!("unexpected Iroh fallback") });
    let exchange = async {
        let (mut peer, _) = listener.accept().await?;
        peer.write_all(b"\0\xff").await?;
        let mut bytes = [0; 2];
        local.read_exact(&mut bytes).await?;
        assert_eq!(&bytes, b"\0\xff");
        local.write_all(b"\xfe\0").await?;
        peer.read_exact(&mut bytes).await?;
        assert_eq!(&bytes, b"\xfe\0");
        peer.shutdown().await?;
        assert_eq!(local.read(&mut bytes).await?, 0);
        Ok::<_, anyhow::Error>(())
    };
    timeout(Duration::from_secs(5), async {
        tokio::try_join!(run, exchange)
    })
    .await??;
    assert!(
        timeout(Duration::from_millis(20), unused.accept())
            .await
            .is_err()
    );
    Ok(())
}

#[test]
fn persistent_private_key() -> Result<()> {
    let dir = tempfile::tempdir()?;
    let state = dir.path().join("n2t");
    let id = identity(&state)?.public();
    assert_eq!(identity(&state)?.public(), id);
    assert!(!state.join("iroh.enabled").try_exists()?);
    assert_eq!(
        fs::read_to_string(state.join("iroh.id"))?,
        format!("{}\n", id.to_z32())
    );
    let key = state.join("iroh.key");
    assert_eq!(fs::metadata(&key)?.mode() & 0o777, 0o600);
    fs::set_permissions(&key, fs::Permissions::from_mode(0o644))?;
    assert!(identity(&state).is_err());
    fs::set_permissions(&key, fs::Permissions::from_mode(0o600))?;
    assert_eq!(read_key(&state)?.public(), id);
    fs::write(&key, b"broken")?;
    assert!(identity(&state).is_err());
    assert_eq!(fs::read(key)?, b"broken");
    Ok(())
}

async fn request(listener: &UnixListener, routes: &Routes, command: &str) -> Result<String> {
    let mut socket = UnixStream::connect(listener.local_addr()?.as_pathname().unwrap()).await?;
    socket.write_all(command.as_bytes()).await?;
    socket.shutdown().await?;
    routes.control(listener.accept().await?.0).await?;
    let mut reply = String::new();
    socket.read_to_string(&mut reply).await?;
    Ok(reply)
}

#[tokio::test]
async fn enrollment_conflict_revocation_and_expiry() -> Result<()> {
    let dir = tempfile::tempdir()?;
    let control = bind_control(&dir.path().join("iroh.sock"))?;
    let first = dir.path().join("first.sock");
    let second = dir.path().join("second.sock");
    let _first = bind_control(&first)?;
    let _second = bind_control(&second)?;
    let server = transport::loopback().await?;
    let routes = Routes::new(&server, "127.0.0.1:22".parse()?);
    let a = "ab".repeat(32);
    let b = "cd".repeat(32);
    let register = format!("ENROLL {a} {} 120\n", first.display());
    let other = format!("ENROLL {b} {} 120\n", second.display());
    let revoke = format!("UNENROLL {a}\n");
    assert_eq!(request(&control, &routes, &register).await?, "OK\n");
    for rejected in [
        other.clone(),
        format!("ENROLL {a} {} 120\n", second.display()),
        format!("UNENROLL {b}\n"),
        format!("UNENROLL {a} extra\n"),
        format!("UNENROLL {}\n", a.to_uppercase()),
        "UNENROLL\n".into(),
    ] {
        assert_eq!(request(&control, &routes, &rejected).await?, "ERR\n");
    }
    assert!(routes.destination(&[0xcd; 32]).is_err());
    let (path, _, slot) = routes.destination(&[0xab; 32])?;
    assert_eq!(path, first);
    assert!(routes.destination(&[0xab; 32]).is_err());
    drop(slot);
    let _retry = routes.destination(&[0xab; 32])?;
    assert_eq!(request(&control, &routes, &revoke).await?, "OK\n");
    assert_eq!(request(&control, &routes, &other).await?, "OK\n");
    assert_eq!(request(&control, &routes, &revoke).await?, "ERR\n");
    assert!(routes.destination(&[0xab; 32]).is_err());
    assert_eq!(routes.destination(&[0xcd; 32])?.0, second);
    routes.enrollment.lock().unwrap().as_mut().unwrap().expires = Instant::now();
    assert_eq!(request(&control, &routes, &register).await?, "OK\n");
    server.close().await;
    Ok(())
}

#[tokio::test]
async fn control_and_forwarding() -> Result<()> {
    timeout(Duration::from_secs(15), async {
        let dir = tempfile::tempdir()?;
        let runtime = dir.path().join("n2t");
        let _lock = lock_runtime(&runtime)?;
        assert!(lock_runtime(&runtime).is_err());
        let path = runtime.join("iroh.sock");
        drop(bind_control(&path)?);
        let control = bind_control(&path)?;
        private_socket(&path)?;
        let local = TcpListener::bind("127.0.0.1:0").await?;
        let enroll_path = path.with_file_name("enroll.sock");
        let enroll = UnixListener::bind(&enroll_path)?;
        fs::set_permissions(&enroll_path, fs::Permissions::from_mode(0o600))?;
        let server = transport::loopback().await?;
        let client = transport::loopback().await?;
        let remote = EndpointAddr::new(server.id()).with_ip_addr(server.bound_sockets()[0]);
        let routes = Routes::new(&server, local.local_addr()?);
        assert_eq!(
            request(&control, &routes, "ID\n").await?,
            format!("{} {}\n", routes.id, routes.ssh.port())
        );
        let path = enroll_path.display();
        let selector = "ab".repeat(32);
        for bad in [
            format!("ENROLL {} {path} 5\n", selector.to_uppercase()),
            format!("ENROLL {selector} {path} 0\n"),
            "ID".to_string(),
        ] {
            assert_eq!(request(&control, &routes, &bad).await?, "ERR\n");
        }
        let register = format!("ENROLL {selector} {path} 120\n");
        assert_eq!(request(&control, &routes, &register).await?, "OK\n");

        let busy = routes.handshakes.try_acquire_many(4)?;
        let (handler, _peer) = tokio::join!(
            async { routes.accept(server.accept().await.unwrap()).await },
            client.connect(remote.clone(), transport::ENROLL)
        );
        assert!(handler.unwrap_err().is::<tokio::sync::TryAcquireError>());

        // A bound, non-listening port refuses TCP without a port reuse race.
        let refused = TcpSocket::new_v4()?;
        refused.bind("127.0.0.1:0".parse()?)?;
        for options in [
            vec![],
            vec!["--lan".to_owned(), refused.local_addr()?.to_string()],
            vec![
                "--lan".into(),
                "[fe80::1%n2t-missing-interface]:22".into(),
                "--lan".into(),
                refused.local_addr()?.to_string(),
            ],
        ] {
            let mut dial = Dial::parse(std::iter::once(routes.id.clone()).chain(options))?;
            dial.remote = dial.remote.with_ip_addr(server.bound_sockets()[0]);
            let handler = async { routes.accept(server.accept().await.unwrap()).await };
            let caller = async {
                let mut output = Vec::new();
                dial.run(&b"request"[..], &mut output, transport::loopback())
                    .await?;
                assert_eq!(output, [BANNER, b"\0\xffresponse"].concat());
                Ok::<_, anyhow::Error>(())
            };
            let backend = async { respond(local.accept().await?.0).await };
            tokio::try_join!(handler, caller, backend)?;
        }
        drop(busy);

        let revoke = format!("UNENROLL {selector}\n");
        let mut dial =
            Dial::parse([routes.id.clone(), "--enroll-selector".into(), selector].into_iter())?;
        dial.remote = dial.remote.with_ip_addr(server.bound_sockets()[0]);
        let (mut desktop, proxy) = io::duplex(64);
        let (input, output) = io::split(proxy);
        let handler = async { routes.accept(server.accept().await.unwrap()).await };
        let exchange = async {
            // The selector must reach the daemon before the desktop writes to stdin.
            let (mut backend, _) = enroll.accept().await?;
            backend.write_all(b"nonce\n").await?;
            let mut bytes = [0; 6];
            desktop.read_exact(&mut bytes).await?;
            assert_eq!(&bytes, b"nonce\n");
            desktop.write_all(b"proof\n").await?;
            backend.read_exact(&mut bytes).await?;
            assert_eq!(&bytes, b"proof\n");
            assert!(routes.destination(&[0xab; 32]).is_err());
            assert_eq!(request(&control, &routes, &revoke).await?, "OK\n");
            backend.write_all(b"ok\n").await?;
            backend.shutdown().await?;
            let mut reply = Vec::new();
            desktop.read_to_end(&mut reply).await?;
            assert_eq!(reply, b"ok\n");
            Ok::<_, anyhow::Error>(())
        };
        tokio::try_join!(
            handler,
            dial.run(input, output, transport::loopback()),
            exchange
        )?;

        // A rejected dial with stdin at EOF must fail even if the request was ACKed.
        let reject = async |selector| -> Result<()> {
            let mut dial = loopback_dial(&server)?;
            dial.selector = Some(selector);
            let mut output = Vec::new();
            let (handler, caller) = tokio::join!(
                async { routes.accept(server.accept().await.unwrap()).await },
                dial.run(io::empty(), &mut output, async { Ok(client.clone()) }),
            );
            assert!(handler.is_err());
            assert!(output.is_empty());
            let error = format!("{:#}", caller.expect_err("rejection returned orderly EOF"));
            assert!(
                error.contains("closed by peer: enrollment rejected"),
                "{error}"
            );
            Ok(())
        };
        let valid = [0xab; 32];
        reject(valid).await?; // revoked
        assert_eq!(request(&control, &routes, &register).await?, "OK\n");
        reject([0; 32]).await?;
        let busy = routes.destination(&valid)?;
        reject(valid).await?;
        drop(busy);
        routes.enrollment.lock().unwrap().as_mut().unwrap().expires = Instant::now();
        reject(valid).await?;
        assert!(
            timeout(Duration::from_millis(20), enroll.accept())
                .await
                .is_err()
        );
        assert_eq!(request(&control, &routes, &register).await?, "OK\n");
        drop(enroll);
        reject(valid).await?; // backend connection refused
        client.close().await;
        server.close().await;
        Ok(())
    })
    .await?
}

async fn respond(
    mut socket: impl tokio::io::AsyncRead + tokio::io::AsyncWrite + Unpin,
) -> Result<()> {
    // Include binary bytes in the banner write to exercise buffered read-ahead.
    socket.write_all(&[BANNER, b"\0\xff"].concat()).await?;
    let mut data = Vec::new();
    socket.read_to_end(&mut data).await?;
    assert_eq!(data, b"request");
    socket.write_all(b"response").await?;
    Ok(())
}

fn loopback_dial(server: &Endpoint) -> Result<Dial> {
    let mut dial = Dial::parse(std::iter::once(server.id().to_z32()))?;
    dial.remote = dial.remote.with_ip_addr(server.bound_sockets()[0]);
    Ok(dial)
}

async fn accept_ssh(server: &Endpoint, backend: &TcpListener) -> Result<()> {
    let routes = Routes::new(server, backend.local_addr()?);
    routes
        .accept(server.accept().await.context("SSH listener closed")?)
        .await
}

#[tokio::test]
async fn ssh_rejects_non_ssh_before_forwarding() -> Result<()> {
    timeout(Duration::from_secs(10), async {
        let server = transport::loopback().await?;
        let client = transport::loopback().await?;
        let backend = TcpListener::bind("127.0.0.1:0").await?;
        let oversized = [b"SSH-2.0-".as_slice(), &[b'x'; 247], b"\n"].concat();
        for banner in [
            b"220 SMTP ready\r\n".as_slice(),
            b"SSH-invalid\r\n",
            &oversized,
            b"SSH-2.0-incomplete",
            b"",
        ] {
            let peer = async {
                let conn = client
                    .connect(loopback_dial(&server)?.remote, transport::SSH)
                    .await?;
                let (mut send, mut recv) = conn.open_bi().await?;
                send.write_all(b"private request").await?;
                assert!(!matches!(recv.read(&mut [0]).await, Ok(Some(_))));
                Ok::<_, anyhow::Error>(())
            };
            let exchange = async {
                let (mut socket, _) = backend.accept().await?;
                if !banner.is_empty() {
                    socket.write_all(banner).await?;
                    socket.shutdown().await?;
                }
                assert_eq!(socket.read(&mut [0]).await?, 0);
                Ok::<_, anyhow::Error>(())
            };
            let (handler, peer, exchange) =
                tokio::join!(accept_ssh(&server, &backend), peer, exchange);
            let error = handler.unwrap_err();
            assert_eq!(error.is::<tokio::time::error::Elapsed>(), banner.is_empty());
            peer?;
            exchange?;
        }
        client.close().await;
        server.close().await;
        Ok(())
    })
    .await?
}

#[tokio::test]
async fn half_close_timeout_releases_handler_slot() -> Result<()> {
    timeout(Duration::from_secs(5), async {
        let server = transport::loopback().await?;
        let client = transport::loopback().await?;
        let (peer, daemon) = tokio::join!(
            client.connect(loopback_dial(&server)?.remote, transport::SSH),
            async { server.accept().await.unwrap().await }
        );
        let (peer, daemon) = (peer?, daemon?);
        let mut tasks = JoinSet::new();
        for local_first in [true, false] {
            let (mut tx, mut rx) = peer.open_bi().await?;
            tx.write_all(b"?").await?;
            let (send, recv) = daemon.accept_bi().await?;
            let (mut local, proxy) = io::duplex(16);
            tasks.spawn(transport::forward_with_timeout(
                proxy,
                send,
                recv,
                Duration::from_millis(150),
            ));
            assert_eq!(local.read_u8().await?, b'?');
            if local_first {
                local.shutdown().await?;
                assert_eq!(rx.read(&mut [0]).await?, None);
                tx.write_all(b"!").await?;
                assert_eq!(local.read_u8().await?, b'!');
            } else {
                tx.finish()?;
                assert_eq!(local.read(&mut [0]).await?, 0);
                local.write_all(b"!").await?;
                assert_eq!(rx.read_u8().await?, b'!');
            }
            // Hold the other write half open until the handler frees its slot.
            let error = tasks.join_next().await.unwrap()?.unwrap_err();
            assert!(error.is::<tokio::time::error::Elapsed>(), "{error:#}");
            assert!(tasks.is_empty());
        }
        client.close().await;
        server.close().await;
        Ok(())
    })
    .await?
}

#[tokio::test]
async fn iroh_abrupt_peer_disconnect() -> Result<()> {
    timeout(Duration::from_secs(5), async {
        let server = transport::loopback().await?;
        let client = transport::loopback().await?;
        let backend = TcpListener::bind("127.0.0.1:0").await?;
        let peer = async {
            let conn = client
                .connect(loopback_dial(&server)?.remote, transport::SSH)
                .await?;
            let (mut send, mut recv) = conn.open_bi().await?;
            send.write_all(b"request").await?;
            let mut banner = [0; BANNER.len()];
            recv.read_exact(&mut banner).await?;
            assert_eq!(banner, BANNER);
            let mut reply = [0; 8];
            recv.read_exact(&mut reply).await?;
            assert_eq!(&reply, b"response");
            conn.close(1u8.into(), b"test peer disconnected");
            Ok::<_, anyhow::Error>(())
        };
        let exchange = async {
            let (mut socket, _) = backend.accept().await?;
            socket.write_all(BANNER).await?;
            let mut request = [0; 7];
            socket.read_exact(&mut request).await?;
            assert_eq!(&request, b"request");
            socket.write_all(b"response").await?;
            assert_eq!(socket.read(&mut request).await?, 0);
            Ok::<_, anyhow::Error>(())
        };
        let handler = async {
            let error = accept_ssh(&server, &backend)
                .await
                .expect_err("peer closed with both stream halves open");
            assert_eq!(
                error
                    .downcast_ref::<std::io::Error>()
                    .map(std::io::Error::kind),
                Some(ErrorKind::NotConnected),
                "{error:#}"
            );
            Ok::<_, anyhow::Error>(())
        };
        tokio::try_join!(handler, peer, exchange)?;
        client.close().await;
        server.close().await;
        Ok(())
    })
    .await
    .context("abrupt peer disconnect did not release the SSH handler and backend")?
}

#[tokio::test]
async fn iroh_half_close_drains_reply() -> Result<()> {
    timeout(Duration::from_secs(5), async {
        let server = transport::loopback().await?;
        let backend = TcpListener::bind("127.0.0.1:0").await?;
        let client = transport::loopback().await?;
        let (mut desktop, proxy) = io::duplex(64);
        let (input, output) = io::split(proxy);
        let exchange = async {
            desktop.write_all(b"request").await?;
            desktop.shutdown().await?;
            let mut reply = Vec::new();
            desktop.read_to_end(&mut reply).await?;
            assert_eq!(reply, [BANNER, b"\0\xffresponse"].concat());
            Ok::<_, anyhow::Error>(())
        };
        let backend_exchange = async { respond(backend.accept().await?.0).await };
        tokio::try_join!(
            accept_ssh(&server, &backend),
            loopback_dial(&server)?.run(input, output, async { Ok(client) }),
            exchange,
            backend_exchange,
        )?;
        server.close().await;
        Ok(())
    })
    .await
    .context("SSH half-close did not drain the reply and release the handler")?
}

#[tokio::test]
async fn iroh_repeated_dial_close_releases_listeners() -> Result<()> {
    timeout(Duration::from_secs(30), async {
        let dir = tempfile::tempdir()?;
        let path = dir.path().join("iroh.sock");
        let control = bind_control(&path)?;
        let state = dir.path().join("state");
        private_dir(&state)?;
        let marker = state.join("iroh.enabled");
        let target = dir.path().join("untouched");
        fs::write(&target, b"untouched")?;
        std::os::unix::fs::symlink(&target, &marker)?;
        let backend = TcpListener::bind("127.0.0.1:0").await?;
        let server = transport::loopback().await?;
        let server_addr = server.bound_sockets()[0];
        let cycles = async {
            // Exceed the daemon's 128-task limit to catch unreaped handlers.
            for cycle in 1..=129 {
                let client = transport::loopback().await?;
                let client_addr = client.bound_sockets()[0];
                let closed = client.closed();
                let (mut stdin, input) = io::duplex(16);
                stdin.write_all(b"?").await?;
                let mut reply = Vec::new();
                let exchange = async {
                    let (mut socket, _) = backend.accept().await?;
                    socket.write_all(BANNER).await?;
                    let mut request = [0; 1];
                    socket.read_exact(&mut request).await?;
                    assert_eq!(&request, b"?");
                    socket.write_all(b"!").await?;
                    socket.shutdown().await?;
                    assert_eq!(socket.read(&mut request).await?, 0);
                    Ok::<_, anyhow::Error>(())
                };
                tokio::try_join!(
                    loopback_dial(&server)?.run(input, &mut reply, async { Ok(client) }),
                    exchange,
                )
                .with_context(|| format!("SSH dial/close cycle {cycle}"))?;
                assert_eq!(reply, [BANNER, b"!"].concat());
                closed.await;
                wait_for_udp_release(client_addr)
                    .await
                    .with_context(|| format!("rebind client UDP socket after cycle {cycle}"))?;
            }
            server.close().await;
            Ok::<_, anyhow::Error>(())
        };
        tokio::try_join!(
            serve(&server, control, backend.local_addr()?, &state),
            cycles
        )?;
        let meta = fs::symlink_metadata(&marker)?;
        assert!(meta.is_file());
        assert_eq!(meta.uid(), uid());
        assert_eq!(meta.nlink(), 1);
        assert_eq!(meta.mode() & 0o7777, 0o600);
        assert_eq!(
            fs::read_to_string(marker)?,
            format!("{}\n", backend.local_addr()?.port())
        );
        assert_eq!(fs::read(target)?, b"untouched");
        drop(server);
        wait_for_udp_release(server_addr)
            .await
            .context("rebind server UDP socket after shutdown")?;
        assert_eq!(
            UnixStream::connect(&path).await.unwrap_err().kind(),
            ErrorKind::ConnectionRefused
        );
        Ok(())
    })
    .await
    .context("repeated SSH dials or listener shutdown stalled")?
}

async fn wait_for_udp_release(addr: SocketAddr) -> Result<()> {
    // Iroh's socket tasks can relinquish the port after close completes.
    timeout(Duration::from_secs(1), async {
        loop {
            match UdpSocket::bind(addr) {
                Ok(_) => return Ok(()),
                Err(error) if error.kind() == ErrorKind::AddrInUse => {
                    tokio::time::sleep(Duration::from_millis(10)).await;
                }
                Err(error) => return Err(error),
            }
        }
    })
    .await??;
    Ok(())
}
