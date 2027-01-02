#[path = "../../transport.rs"]
mod transport;

use anyhow::{Context, Result, bail, ensure};
use iroh::{Endpoint, EndpointAddr, EndpointId};
use jni::{
    Env, EnvUnowned,
    errors::LogErrorAndDefault,
    jni_str,
    objects::{JByteArray, JClass, JLongArray, JObject, JString, Reference},
    strings::JNIString,
    sys::{jint, jlong, jlongArray},
};
use std::{
    collections::HashMap,
    panic::{AssertUnwindSafe, catch_unwind},
    sync::{
        LazyLock, Mutex, OnceLock,
        atomic::{AtomicI64, Ordering},
    },
    time::Duration,
};
use subtle::ConstantTimeEq;
use tokio::{
    io::AsyncReadExt,
    net::{TcpListener, TcpStream},
    runtime::Runtime,
    sync::OnceCell,
    time::timeout,
};
use tokio_util::sync::CancellationToken;

static RUNTIME: OnceLock<Runtime> = OnceLock::new();
static ENDPOINT: OnceCell<Endpoint> = OnceCell::const_new();
static NEXT_ID: AtomicI64 = AtomicI64::new(1);
static HANDLES: LazyLock<Mutex<HashMap<i64, CancellationToken>>> =
    LazyLock::new(|| Mutex::new(HashMap::new()));

fn parse_id(text: &str) -> Result<EndpointId> {
    ensure!(text.len() == 52, "Invalid Iroh ID length");
    let id = EndpointId::from_z32(text)?;
    ensure!(id.to_z32() == text, "Noncanonical Iroh ID");
    Ok(id)
}

async fn endpoint() -> Result<&'static Endpoint> {
    ENDPOINT.get_or_try_init(|| transport::endpoint(None)).await
}

async fn accept_authenticated(listener: TcpListener, token: [u8; 32]) -> Result<TcpStream> {
    loop {
        let (mut socket, _) = listener.accept().await?;
        let mut received = [0; 32];
        let read = timeout(Duration::from_millis(500), socket.read_exact(&mut received)).await;
        if matches!(read, Ok(Ok(_))) && bool::from(received.ct_eq(&token)) {
            return Ok(socket);
        }
    }
}

async fn bridge(
    listener: TcpListener,
    token: [u8; 32],
    remote: EndpointAddr,
    alpn: &'static [u8],
    preface: Option<[u8; 32]>,
    limit: Duration,
    cancel: CancellationToken,
) -> Result<()> {
    let setup = async {
        let socket = accept_authenticated(listener, token).await?;
        socket.set_nodelay(true)?;
        let conn = endpoint().await?.connect(remote, alpn).await?;
        let (mut send, recv) = conn.open_bi().await?;
        if let Some(bytes) = preface {
            send.write_all(&bytes).await?;
        }
        Ok::<_, anyhow::Error>((socket, conn, send, recv))
    };
    let (socket, conn, send, recv) = tokio::select! {
        biased;
        _ = cancel.cancelled() => return Ok(()),
        result = timeout(limit, setup) => result??,
    };
    tokio::select! {
        _ = cancel.cancelled() => conn.close(0u32.into(), b"cancelled"),
        result = transport::forward(socket, send, recv) => result?,
    }
    Ok(())
}

fn close(id: i64) {
    if let Some(cancel) = HANDLES.lock().unwrap().remove(&id) {
        cancel.cancel();
    }
}

fn jni_call<'local, T: Default>(
    mut env: EnvUnowned<'local>,
    f: impl FnOnce(&mut Env<'local>) -> Result<T>,
) -> T {
    env.with_env(|env| -> jni::errors::Result<T> {
        let error = match catch_unwind(AssertUnwindSafe(|| f(env))) {
            Ok(Ok(value)) => return Ok(value),
            Ok(Err(error)) => error.to_string(),
            Err(_) => "Iroh bridge failed".into(),
        };
        if !env.exception_check() {
            env.throw_new(jni_str!("java/io/IOException"), JNIString::new(error))?;
        }
        Ok(T::default())
    })
    .resolve::<LogErrorAndDefault>()
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_org_n2t_android_IrohBridge_nativeInit<'local>(
    env: EnvUnowned<'local>,
    _: JClass<'local>,
    context: JObject<'local>,
) {
    jni_call(env, |env| {
        ensure!(!context.is_null(), "Missing application context");
        #[cfg(target_os = "android")]
        {
            use jni::{jni_sig, objects::Global};

            static CONTEXT: OnceLock<Global<JObject<'static>>> = OnceLock::new();
            let vm = env.get_java_vm()?;
            let app = env
                .call_method(
                    context,
                    jni_str!("getApplicationContext"),
                    jni_sig!("()Landroid/content/Context;"),
                    &[],
                )?
                .l()?;
            ensure!(!app.is_null(), "Missing application context");
            let app = env.new_global_ref(app)?;
            CONTEXT.get_or_init(|| {
                // Both the VM and this global application reference live for the process.
                unsafe {
                    iroh::dns::install_android_jni_context(
                        vm.get_raw().cast(),
                        app.as_obj().as_raw().cast(),
                    );
                }
                app
            });
        }
        #[cfg(not(target_os = "android"))]
        let _ = env;
        if RUNTIME.get().is_none() {
            let rt = tokio::runtime::Builder::new_multi_thread()
                .worker_threads(2)
                .enable_all()
                .build()?;
            if RUNTIME.set(rt).is_ok() {
                RUNTIME.get().unwrap().spawn(endpoint());
            }
        }
        Ok(())
    });
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_org_n2t_android_IrohBridge_nativeDialAuthenticated<'local>(
    env: EnvUnowned<'local>,
    _: JClass<'local>,
    id: JString<'local>,
    alpn: JString<'local>,
    preface: JByteArray<'local>,
    timeout_ms: jint,
    token: JByteArray<'local>,
) -> jlongArray {
    jni_call(env, |env| {
        let rt = RUNTIME.get().context("Iroh is not initialized")?;
        ensure!(timeout_ms > 0, "Invalid Iroh timeout");
        let remote = parse_id(&id.try_to_string(env)?)?;
        let protocol = alpn.try_to_string(env)?;
        let read32 = |array: &JByteArray| -> Result<[u8; 32]> {
            ensure!(
                !array.is_null() && array.len(env)? == 32,
                "Invalid Iroh field length"
            );
            let mut bytes = [0; 32];
            array.get_region(env, 0, &mut bytes)?;
            Ok(bytes.map(|b| b as u8))
        };
        let token = read32(&token)?;
        let (alpn, preface) = match protocol.as_bytes() {
            transport::SSH if preface.is_null() => (transport::SSH, None),
            transport::ENROLL => (transport::ENROLL, Some(read32(&preface)?)),
            _ => bail!("Invalid Iroh protocol or preface"),
        };
        let listener = rt.block_on(TcpListener::bind(("127.0.0.1", 0)))?;
        let id = NEXT_ID.fetch_add(1, Ordering::Relaxed);
        let result = JLongArray::new(env, 2)?;
        result.set_region(env, 0, &[id, listener.local_addr()?.port().into()])?;
        let cancel = CancellationToken::new();
        HANDLES.lock().unwrap().insert(id, cancel.clone());
        rt.spawn(async move {
            let limit = Duration::from_millis(timeout_ms as u64);
            let _ = bridge(listener, token, remote.into(), alpn, preface, limit, cancel).await;
            close(id);
        });
        Ok(result.into_raw())
    })
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_org_n2t_android_IrohBridge_nativeClose<'local>(
    env: EnvUnowned<'local>,
    _: JClass<'local>,
    id: jlong,
) {
    jni_call(env, |_| {
        close(id);
        Ok(())
    });
}

#[cfg(test)]
mod tests {
    use super::*;
    use tokio::io::AsyncWriteExt;

    #[test]
    fn canonical_z32() -> Result<()> {
        let id = iroh::SecretKey::generate().public();
        let text = id.to_z32();
        assert_eq!(text.len(), 52);
        assert!(text.ends_with(['y', 'o']));
        assert_eq!(parse_id(&text)?, id);
        for bad in [
            text.to_uppercase(),
            text[..51].to_owned(),
            format!("{}b", &text[..51]),
            id.to_string(),
        ] {
            assert!(parse_id(&bad).is_err());
        }
        Ok(())
    }

    #[tokio::test]
    async fn rejects_wrong_and_stalled_clients_then_accepts_token() -> Result<()> {
        timeout(Duration::from_secs(3), async {
            let listener = TcpListener::bind("127.0.0.1:0").await?;
            let addr = listener.local_addr()?;
            let token = [0xab; 32];
            let task = tokio::spawn(accept_authenticated(listener, token));
            let mut wrong = TcpStream::connect(addr).await?;
            let mut invalid = token;
            invalid[31] ^= 1;
            wrong.write_all(&invalid).await?;
            assert_eq!(wrong.read(&mut [0]).await?, 0);

            let mut stalled = TcpStream::connect(addr).await?;
            stalled.write_all(&token[..31]).await?;
            let mut client = TcpStream::connect(addr).await?;
            client.write_all(&token).await?;
            client.write_all(b"ok").await?;
            assert_eq!(stalled.read(&mut [0]).await?, 0);
            let mut accepted = task.await??;
            let mut payload = [0; 2];
            accepted.read_exact(&mut payload).await?;
            assert_eq!(&payload, b"ok");
            Ok(())
        })
        .await?
    }

    #[tokio::test]
    async fn bridge_preface_and_cancel() -> Result<()> {
        let limit = Duration::from_secs(5);
        timeout(limit, async {
            ENDPOINT.set(transport::loopback().await?)?;
            // Hold the handshake open so cancellation must interrupt the dial.
            let stalled = tokio::net::UdpSocket::bind("127.0.0.1:0").await?;
            let remote = EndpointAddr::new(iroh::SecretKey::generate().public())
                .with_ip_addr(stalled.local_addr()?);
            let listen = TcpListener::bind("127.0.0.1:0").await?;
            let mut socket = TcpStream::connect(listen.local_addr()?).await?;
            let token = [17; 32];
            socket.write_all(&token).await?;
            let cancel = CancellationToken::new();
            let task = tokio::spawn(bridge(
                listen,
                token,
                remote,
                transport::SSH,
                None,
                limit,
                cancel.clone(),
            ));
            stalled.recv_from(&mut [0; 1500]).await?;
            cancel.cancel();
            task.await??;
            assert_eq!(socket.read(&mut [0]).await?, 0);

            let server = transport::loopback().await?;
            let addr = EndpointAddr::new(server.id()).with_ip_addr(server.bound_sockets()[0]);
            let listen = TcpListener::bind("127.0.0.1:0").await?;
            let port = listen.local_addr()?;
            let cancel = CancellationToken::new();
            HANDLES.lock().unwrap().insert(1, cancel.clone());
            let task = tokio::spawn(bridge(
                listen,
                token,
                addr,
                transport::ENROLL,
                Some([42; 32]),
                limit,
                cancel,
            ));
            let mut socket = TcpStream::connect(port).await?;
            socket.write_all(&token).await?;
            let conn = server.accept().await.unwrap().await?;
            let (mut send, mut recv) = conn.accept_bi().await?;
            let mut bytes = [0; 32];
            recv.read_exact(&mut bytes).await?;
            assert_eq!(bytes, [42; 32]);
            send.write_all(b"hello").await?;
            socket.read_exact(&mut bytes[..5]).await?;
            assert_eq!(&bytes[..5], b"hello");
            socket.write_all(b"ok").await?;
            recv.read_exact(&mut bytes[..2]).await?;
            assert_eq!(&bytes[..2], b"ok");
            close(1);
            close(1);
            task.await??;
            assert_eq!(socket.read(&mut bytes).await?, 0);
            conn.closed().await;
            server.close().await;
            endpoint().await?.close().await;
            Ok(())
        })
        .await?
    }
}
