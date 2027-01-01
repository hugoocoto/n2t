use super::*;
use tokio::net::{TcpListener, TcpSocket};

#[test]
fn dial_arguments() -> Result<()> {
    let id = SecretKey::generate().public();
    let text = id.to_z32();
    let parse = |args: &[&str]| Dial::parse(args.iter().map(|s| s.to_string()));
    let dial = parse(&[&text])?;
    assert_eq!(dial.remote.id, id);
    assert_eq!(dial.lan, None);
    assert_eq!(dial.lan_timeout, Duration::from_millis(250));
    assert_eq!(dial.selector, None);
    let dial = parse(&[&text, "--lan-timeout-ms", "42", "--lan", "desk.local:22"])?;
    assert_eq!(dial.lan, Some(("desk.local".into(), 22)));
    assert_eq!(dial.lan_timeout, Duration::from_millis(42));
    parse(&[&text, "--lan", "[::1]:22"])?;
    let scoped = parse(&[&text, "--lan", "[fe80::1%eth0]:22"])?;
    assert_eq!(scoped.lan, Some(("fe80::1%eth0".into(), 22)));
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
    assert!(parse(&[&text, "--lan", "a:1", "--lan", "b:2"]).is_err());
    assert!(parse(&[&text, "--enroll-selector", &hex, "--lan", "host:22"]).is_err());
    Ok(())
}

#[tokio::test]
async fn dial_lan_first_and_remote_eof() -> Result<()> {
    let listener = TcpListener::bind("127.0.0.1:0").await?;
    let dial = Dial::parse(
        [
            SecretKey::generate().public().to_z32(),
            "--lan".into(),
            listener.local_addr()?.to_string(),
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
    Ok(())
}

#[test]
fn persistent_private_key() -> Result<()> {
    let dir = tempfile::tempdir()?;
    let state = dir.path().join("n2t");
    let id = identity(&state)?.public();
    assert_eq!(identity(&state)?.public(), id);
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
        let routes = Routes {
            id: server.id().to_z32(),
            ssh: local.local_addr()?,
            enrollment: Mutex::new(None),
        };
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

        // A bound, non-listening port refuses TCP without a port reuse race.
        let refused = TcpSocket::new_v4()?;
        refused.bind("127.0.0.1:0".parse()?)?;
        for options in [
            vec![],
            vec!["--lan".to_owned(), refused.local_addr()?.to_string()],
            vec!["--lan".into(), "[fe80::1%n2t-missing-interface]:22".into()],
        ] {
            let mut dial = Dial::parse(std::iter::once(routes.id.clone()).chain(options))?;
            dial.remote = dial.remote.with_ip_addr(server.bound_sockets()[0]);
            let handler = async { routes.accept(server.accept().await.unwrap()).await };
            let caller = async {
                let mut output = Vec::new();
                dial.run(&b"request"[..], &mut output, transport::loopback())
                    .await?;
                assert_eq!(output, b"response");
                Ok::<_, anyhow::Error>(())
            };
            let backend = async { respond(local.accept().await?.0).await };
            tokio::try_join!(handler, caller, backend)?;
        }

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

        for expired in [false, true] {
            if expired {
                routes.enrollment.lock().unwrap().as_mut().unwrap().expires = Instant::now();
            }
            let handler = async { routes.accept(server.accept().await.unwrap()).await };
            let caller = async {
                let conn = client.connect(remote.clone(), transport::ENROLL).await?;
                let (mut send, _) = conn.open_bi().await?;
                send.write_all(&[if expired { 0xab } else { 0 }; 32])
                    .await?;
                conn.closed().await;
                Ok::<_, anyhow::Error>(())
            };
            let (result, sent) = tokio::join!(handler, caller);
            sent?;
            assert!(result.is_err());
            assert!(
                timeout(Duration::from_millis(20), enroll.accept())
                    .await
                    .is_err()
            );
        }
        client.close().await;
        server.close().await;
        Ok(())
    })
    .await?
}

async fn respond(
    mut socket: impl tokio::io::AsyncRead + tokio::io::AsyncWrite + Unpin,
) -> Result<()> {
    let mut data = Vec::new();
    socket.read_to_end(&mut data).await?;
    assert_eq!(data, b"request");
    socket.write_all(b"response").await?;
    Ok(())
}
