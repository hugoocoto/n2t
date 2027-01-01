#[path = "../../transport.rs"]
mod transport;

use anyhow::{Context, Result, bail, ensure};
use data_encoding::HEXLOWER;
use iroh::{Endpoint, EndpointAddr, EndpointId, SecretKey, endpoint::Incoming};
use std::{
    env,
    fs::{self, File, OpenOptions},
    io::{Read, Write},
    net::{Ipv6Addr, SocketAddr},
    os::unix::fs::{DirBuilderExt, FileTypeExt, MetadataExt, OpenOptionsExt, PermissionsExt},
    path::{Path, PathBuf},
    sync::{Arc, Mutex},
    time::{Duration, Instant},
};
use subtle::ConstantTimeEq;
use tempfile::NamedTempFile;
use tokio::{
    io::{self, AsyncBufReadExt, AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt, BufReader},
    net::{TcpStream, UnixListener, UnixStream},
    signal::unix::{SignalKind, signal},
    task::JoinSet,
    time::timeout,
};

fn uid() -> u32 {
    // geteuid takes no arguments and cannot fail.
    unsafe { libc::geteuid() }
}

fn private_dir(path: &Path) -> Result<()> {
    fs::DirBuilder::new()
        .recursive(true)
        .mode(0o700)
        .create(path)?;
    let meta = fs::symlink_metadata(path)?;
    ensure!(
        meta.is_dir() && meta.uid() == uid() && meta.mode() & 0o077 == 0,
        "Expected a private directory owned by this user: {}",
        path.display()
    );
    Ok(())
}

fn read_key(dir: &Path) -> Result<SecretKey> {
    let mut file = OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK)
        .open(dir.join("iroh.key"))?;
    let meta = file.metadata()?;
    ensure!(
        meta.is_file()
            && meta.uid() == uid()
            && meta.mode() & 0o777 == 0o600
            && meta.nlink() == 1
            && meta.len() == 32,
        "Expected a private 32-byte iroh.key with mode 0600"
    );
    let mut bytes = [0; 32];
    file.read_exact(&mut bytes)?;
    Ok(SecretKey::from_bytes(&bytes))
}

fn identity(dir: &Path) -> Result<SecretKey> {
    private_dir(dir)?;
    let path = dir.join("iroh.key");
    let key = if path.try_exists()? {
        read_key(dir)?
    } else {
        let key = SecretKey::generate();
        let mut file = NamedTempFile::new_in(dir)?;
        file.write_all(&key.to_bytes())?;
        file.as_file().sync_all()?;
        file.persist_noclobber(path)?;
        key
    };
    let mut file = NamedTempFile::new_in(dir)?;
    writeln!(file, "{}", key.public().to_z32())?;
    file.persist(dir.join("iroh.id"))?;
    Ok(key)
}

fn private_socket(path: &Path) -> Result<()> {
    let meta = fs::symlink_metadata(path)?;
    ensure!(
        path.is_absolute()
            && meta.file_type().is_socket()
            && meta.uid() == uid()
            && meta.mode() & 0o777 == 0o600,
        "Expected a private Unix socket"
    );
    Ok(())
}

fn lock_runtime(dir: &Path) -> Result<File> {
    private_dir(dir)?;
    // Serialize stale socket recovery and hold the lock until unlink on shutdown.
    let lock = File::open(dir)?;
    lock.try_lock().context("n2t-iroh already running")?;
    Ok(lock)
}

fn bind_control(path: &Path) -> Result<UnixListener> {
    if path.try_exists()? {
        private_socket(path)?;
        fs::remove_file(path)?;
    }
    let listener = UnixListener::bind(path)?;
    fs::set_permissions(path, fs::Permissions::from_mode(0o600))?;
    Ok(listener)
}

fn parse_selector(hex: &str) -> Result<[u8; 32]> {
    let mut selector = [0; 32];
    ensure!(hex.len() == 64, "Invalid selector length");
    HEXLOWER
        .decode_mut(hex.as_bytes(), &mut selector)
        .map_err(|e| e.error)?;
    Ok(selector)
}

struct Enrollment {
    selector: [u8; 32],
    path: PathBuf,
    expires: Instant,
}

impl Enrollment {
    fn parse(request: &str) -> Result<Self> {
        let mut fields = request.split(' ');
        ensure!(fields.next() == Some("ENROLL"), "Invalid command");
        let selector = parse_selector(fields.next().context("Missing selector")?)?;
        let path = PathBuf::from(fields.next().context("Missing socket path")?);
        let ttl = fields.next().context("Missing TTL")?;
        ensure!(
            fields.next().is_none() && ttl.bytes().all(|b| b.is_ascii_digit()),
            "Invalid TTL"
        );
        let ttl = ttl.parse::<u64>()?;
        ensure!((1..=120).contains(&ttl), "TTL exceeds pairing window");
        private_socket(&path)?;
        Ok(Self {
            selector,
            path,
            expires: Instant::now() + Duration::from_secs(ttl),
        })
    }
}

struct Routes {
    id: String,
    ssh: SocketAddr,
    enrollment: Mutex<Option<Enrollment>>,
}

impl Routes {
    async fn control(&self, mut socket: UnixStream) -> Result<()> {
        ensure!(socket.peer_cred()?.uid() == uid(), "Wrong control peer UID");
        let mut line = String::new();
        BufReader::new((&mut socket).take(256))
            .read_line(&mut line)
            .await?;
        let reply = match line.strip_suffix('\n') {
            Some("ID") => format!("{} {}\n", self.id, self.ssh.port()),
            Some(command) if let Ok(route) = Enrollment::parse(command) => {
                *self.enrollment.lock().unwrap() = Some(route);
                "OK\n".into()
            }
            _ => "ERR\n".into(),
        };
        socket.write_all(reply.as_bytes()).await?;
        Ok(())
    }

    fn destination(&self, selector: &[u8; 32]) -> Result<(PathBuf, Instant)> {
        let mut routes = self.enrollment.lock().unwrap();
        if routes.as_ref().is_some_and(|r| r.expires <= Instant::now()) {
            *routes = None;
        }
        let route = routes.as_ref().context("No active enrollment")?;
        ensure!(
            bool::from(route.selector.ct_eq(selector)),
            "Unknown enrollment"
        );
        Ok((route.path.clone(), route.expires))
    }

    async fn accept(&self, incoming: Incoming) -> Result<()> {
        let limit = Duration::from_secs(10);
        let conn = timeout(limit, incoming).await??;
        let (mut send, mut recv) = timeout(limit, conn.accept_bi()).await??;
        match conn.alpn() {
            transport::SSH => {
                let tcp = timeout(limit, TcpStream::connect(self.ssh)).await??;
                tcp.set_nodelay(true)?;
                // A different service may have taken over the configured loopback port.
                let mut tcp = BufReader::new(tcp);
                let banner = timeout(Duration::from_secs(5), ssh_banner(&mut tcp)).await??;
                timeout(limit, send.write_all(&banner)).await??;
                transport::forward(tcp, send, recv).await
            }
            transport::ENROLL => {
                let mut selector = [0; 32];
                timeout(limit, recv.read_exact(&mut selector)).await??;
                let (path, expires) = self.destination(&selector)?;
                private_socket(&path)?;
                tokio::time::timeout_at(expires.into(), async {
                    let socket = UnixStream::connect(path).await?;
                    ensure!(
                        socket.peer_cred()?.uid() == uid(),
                        "Wrong enrollment peer UID"
                    );
                    transport::forward(socket, send, recv).await
                })
                .await?
            }
            _ => bail!("Unknown ALPN"),
        }
    }
}

async fn ssh_banner(tcp: &mut BufReader<TcpStream>) -> Result<Vec<u8>> {
    let mut banner = Vec::new();
    tcp.take(255).read_until(b'\n', &mut banner).await?;
    let (version, software) = std::str::from_utf8(&banner)?
        .strip_suffix('\n')
        .and_then(|line| line.strip_prefix("SSH-"))
        .and_then(|id| id.split_once('-'))
        .context("Expected an SSH identification line")?;
    let digits = |s: &str| !s.is_empty() && s.bytes().all(|b| b.is_ascii_digit());
    ensure!(
        version
            .split_once('.')
            .is_some_and(|(a, b)| digits(a) && digits(b))
            && software
                .as_bytes()
                .first()
                .is_some_and(u8::is_ascii_graphic)
            && !software.contains('\0'),
        "Invalid SSH identification line"
    );
    Ok(banner)
}

async fn serve(
    endpoint: &Endpoint,
    control: UnixListener,
    ssh: SocketAddr,
    state: &Path,
) -> Result<()> {
    let routes = Arc::new(Routes {
        id: endpoint.id().to_z32(),
        ssh,
        enrollment: Mutex::new(None),
    });
    let mut term = signal(SignalKind::terminate())?;
    let mut tasks = JoinSet::new();
    let marker = NamedTempFile::new_in(state)?;
    marker
        .as_file()
        .set_permissions(fs::Permissions::from_mode(0o600))?;
    marker.persist(state.join("iroh.enabled"))?;
    loop {
        tokio::select! {
            _ = term.recv() => break,
            result = tokio::signal::ctrl_c() => { result?; break; }
            socket = control.accept() => {
                let (socket, _) = socket?;
                let routes = routes.clone();
                tasks.spawn(async move {
                    let _ = timeout(Duration::from_secs(2), routes.control(socket)).await;
                });
            }
            incoming = endpoint.accept() => {
                let Some(incoming) = incoming else { break };
                if tasks.len() >= 128 {
                    incoming.refuse();
                    continue;
                }
                let routes = routes.clone();
                tasks.spawn(async move {
                    let _ = routes.accept(incoming).await;
                });
            }
            Some(_) = tasks.join_next() => {}
        }
    }
    tasks.shutdown().await;
    Ok(())
}

fn default_state() -> Result<PathBuf> {
    if let Some(path) = env::var_os("XDG_STATE_HOME")
        .map(PathBuf::from)
        .filter(|p| p.is_absolute())
    {
        return Ok(path.join("n2t"));
    }
    Ok(PathBuf::from(env::var_os("HOME").context("Missing HOME")?).join(".local/state/n2t"))
}

const USAGE: &str = "Usage: n2t-iroh serve [--ssh-addr 127.0.0.1:22] [--state-dir DIR]
       n2t-iroh id [--state-dir DIR]
       n2t-iroh dial Z32 [--lan HOST:PORT] [--lan-timeout-ms 250]
       n2t-iroh dial Z32 --enroll-selector HEX64";

struct Dial {
    remote: EndpointAddr,
    lan: Option<(String, u16)>,
    lan_timeout: Duration,
    selector: Option<[u8; 32]>,
}

fn parse_lan(value: &str) -> Result<(String, u16)> {
    let (host, port) = value.rsplit_once(':').context(USAGE)?;
    let valid_name = |name: &str| {
        !name.is_empty()
            && name
                .bytes()
                .all(|b| b.is_ascii_alphanumeric() || b"._-".contains(&b))
    };
    let host = if let Some(ip) = host.strip_prefix('[').and_then(|s| s.strip_suffix(']')) {
        let addr = if let Some((addr, zone)) = ip.split_once('%') {
            ensure!(valid_name(zone), "Invalid IPv6 zone");
            addr
        } else {
            ip
        };
        addr.parse::<Ipv6Addr>()?;
        ip
    } else {
        ensure!(valid_name(host), "Invalid LAN address");
        host
    };
    ensure!(port.bytes().all(|b| b.is_ascii_digit()), "Invalid LAN port");
    let port = port.parse::<u16>()?;
    ensure!(port != 0, "Invalid LAN port");
    Ok((host.to_owned(), port))
}

impl Dial {
    fn parse(mut args: impl Iterator<Item = String>) -> Result<Self> {
        let text = args.next().context(USAGE)?;
        ensure!(text.len() == 52, "Invalid Iroh ID length");
        let id = EndpointId::from_z32(&text)?;
        ensure!(id.to_z32() == text, "Noncanonical Iroh ID");
        let mut lan = None;
        let mut millis = None;
        let mut selector = None;
        while let Some(flag) = args.next() {
            let value = args.next().context(USAGE)?;
            match flag.as_str() {
                "--lan" if lan.is_none() => lan = Some(parse_lan(&value)?),
                "--lan-timeout-ms" if millis.is_none() => {
                    ensure!(value.bytes().all(|b| b.is_ascii_digit()), USAGE);
                    let ms = value.parse::<u64>()?;
                    ensure!(ms > 0, "Invalid LAN timeout");
                    millis = Some(ms);
                }
                "--enroll-selector" if selector.is_none() => {
                    selector = Some(parse_selector(&value)?)
                }
                _ => bail!(USAGE),
            }
        }
        ensure!(
            selector.is_none() || (lan.is_none() && millis.is_none()),
            USAGE
        );
        Ok(Self {
            remote: id.into(),
            lan,
            lan_timeout: Duration::from_millis(millis.unwrap_or(250)),
            selector,
        })
    }

    async fn run(
        self,
        input: impl AsyncRead + Unpin,
        output: impl AsyncWrite + Unpin,
        endpoint: impl Future<Output = Result<Endpoint>>,
    ) -> Result<()> {
        if let Some(lan) = self.lan
            && let Ok(Ok(mut tcp)) = timeout(self.lan_timeout, TcpStream::connect(lan)).await
        {
            tcp.set_nodelay(true)?;
            let (recv, send) = tcp.split();
            return relay(input, output, recv, send).await;
        }
        let endpoint = endpoint.await?;
        let alpn = if self.selector.is_some() {
            transport::ENROLL
        } else {
            transport::SSH
        };
        let conn = endpoint.connect(self.remote, alpn).await?;
        let (mut send, recv) = conn.open_bi().await?;
        if let Some(selector) = self.selector {
            send.write_all(&selector).await?;
        }
        relay(input, output, recv, &mut send).await?;
        timeout(Duration::from_secs(10), send.stopped()).await??;
        endpoint.close().await;
        Ok(())
    }
}

async fn relay(
    mut input: impl AsyncRead + Unpin,
    mut output: impl AsyncWrite + Unpin,
    mut recv: impl AsyncRead + Unpin,
    mut send: impl AsyncWrite + Unpin,
) -> Result<()> {
    // Drain replies after stdin EOF, but don't wait for stdin when the peer closes.
    let replies = io::copy(&mut recv, &mut output);
    tokio::pin!(replies);
    tokio::select! {
        result = io::copy(&mut input, &mut send) => {
            result?;
            send.shutdown().await?;
            replies.await?;
        }
        result = &mut replies => {
            result?;
            send.shutdown().await?;
        }
    }
    Ok(())
}

fn main() -> Result<()> {
    let mut args = env::args().skip(1);
    let command = args.next().context(USAGE)?;
    if command == "--help" || command == "-h" {
        println!("{USAGE}");
        return Ok(());
    }
    if command == "dial" {
        let dial = Dial::parse(args)?;
        let runtime = tokio::runtime::Runtime::new()?;
        let result =
            runtime.block_on(dial.run(io::stdin(), io::stdout(), transport::endpoint(None)));
        // Tokio's blocking stdin read cannot be cancelled on remote EOF.
        runtime.shutdown_background();
        return result;
    }
    ensure!(command == "serve" || command == "id", USAGE);
    let mut state = None;
    let mut ssh = SocketAddr::from(([127, 0, 0, 1], 22));
    while let Some(flag) = args.next() {
        let value = args.next().context(USAGE)?;
        match flag.as_str() {
            "--ssh-addr" if command == "serve" => ssh = value.parse()?,
            "--state-dir" => state = Some(PathBuf::from(value)),
            _ => bail!(USAGE),
        }
    }
    ensure!(
        ssh.ip().is_loopback() && ssh.port() != 0,
        "SSH address must be loopback with a nonzero port"
    );
    let state = match state {
        Some(path) => path,
        None => default_state()?,
    };
    if command == "id" {
        println!("{}", identity(&state)?.public().to_z32());
        return Ok(());
    }
    run_server(state, ssh)
}

#[tokio::main]
async fn run_server(state: PathBuf, ssh: SocketAddr) -> Result<()> {
    let runtime = PathBuf::from(env::var_os("XDG_RUNTIME_DIR").context("Missing XDG_RUNTIME_DIR")?);
    ensure!(
        runtime.is_absolute(),
        "Expected an absolute XDG_RUNTIME_DIR"
    );
    let dir = runtime.join("n2t");
    let _lock = lock_runtime(&dir)?;
    let path = dir.join("iroh.sock");
    let key = identity(&state)?;
    let endpoint = transport::endpoint(Some(key)).await?;
    let control = bind_control(&path)?;
    let result = serve(&endpoint, control, ssh, &state).await;
    fs::remove_file(path)?;
    endpoint.close().await;
    result
}

#[cfg(test)]
mod tests;
