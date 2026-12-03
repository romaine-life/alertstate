//! A raw TCP server for the tests and the comparison, the Rust twin of the Go comparison's
//! `rawServer` (compare_publish_test.go; feed-client has the same pair): it answers each request with scripted bytes and
//! keeps each request normalized (its request line, its headers with lower-case names
//! sorted, its body).

use std::io::{BufRead, BufReader, Read, Write};
use std::net::{Shutdown, TcpListener, TcpStream};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::JoinHandle;
use std::time::Duration;

/// What the server does once it has written a reply.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum After {
    Close,
    /// Holds the connection until the client closes it.
    Hang,
    /// Reads the next request on the same connection.
    Keep,
}

#[derive(Clone, Debug)]
pub(crate) struct Reply {
    pub raw: Vec<u8>,
    pub after: After,
}

impl Reply {
    /// An answer of `status` with `body` and a length, closing the connection.
    pub fn http(status: &str, body: &str) -> Reply {
        Reply {
            raw: format!(
                "HTTP/1.1 {status}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
                body.len()
            )
            .into_bytes(),
            after: After::Close,
        }
    }
}

const ACCEPTED: &str = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 17\r\nConnection: close\r\n\r\n{\"id\":\"accepted\"}";

type Script = Arc<dyn Fn(usize, &str) -> Reply + Send + Sync>;

struct Shared {
    addr: String,
    script: Script,
    count: Mutex<usize>,
    requests: Mutex<Vec<Vec<u8>>>,
    stopped: AtomicBool,
}

pub(crate) struct Server {
    shared: Arc<Shared>,
    accept: Option<JoinHandle<()>>,
    conns: Arc<Mutex<Vec<JoinHandle<()>>>>,
}

impl Server {
    /// A server answering with `replies` in turn, then with ntfy's acceptance.
    pub fn replies(replies: Vec<Reply>) -> Server {
        Server::script(move |n, _| {
            replies.get(n).cloned().unwrap_or(Reply {
                raw: ACCEPTED.as_bytes().to_vec(),
                after: After::Close,
            })
        })
    }

    /// A server answering the `n`th request (from 0), given its normalized text, with what
    /// `script` gives.
    pub fn script(script: impl Fn(usize, &str) -> Reply + Send + Sync + 'static) -> Server {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap().to_string();
        let shared = Arc::new(Shared {
            addr,
            script: Arc::new(script),
            count: Mutex::new(0),
            requests: Mutex::new(Vec::new()),
            stopped: AtomicBool::new(false),
        });
        let conns: Arc<Mutex<Vec<JoinHandle<()>>>> = Arc::default();
        let (s, c) = (shared.clone(), conns.clone());
        let accept = std::thread::spawn(move || {
            for stream in listener.incoming() {
                if s.stopped.load(Ordering::SeqCst) {
                    return;
                }
                let Ok(stream) = stream else { continue };
                let s = s.clone();
                c.lock()
                    .unwrap()
                    .push(std::thread::spawn(move || serve(&s, stream)));
            }
        });
        Server {
            shared,
            accept: Some(accept),
            conns,
        }
    }

    pub fn addr(&self) -> &str {
        &self.shared.addr
    }

    pub fn url(&self) -> String {
        format!("http://{}", self.shared.addr)
    }

    /// The requests since the last `take`, normalized, the server's address as `<server>`.
    pub fn take(&self) -> Vec<Vec<u8>> {
        std::mem::take(&mut *self.shared.requests.lock().unwrap())
    }
}

impl Drop for Server {
    fn drop(&mut self) {
        self.shared.stopped.store(true, Ordering::SeqCst);
        let _ = TcpStream::connect(&self.shared.addr);
        if let Some(a) = self.accept.take() {
            let _ = a.join();
        }
        for c in std::mem::take(&mut *self.conns.lock().unwrap()) {
            let _ = c.join();
        }
    }
}

fn serve(s: &Shared, stream: TcpStream) {
    let _ = stream.set_read_timeout(Some(Duration::from_millis(50)));
    let mut writer = stream.try_clone().unwrap();
    let mut r = BufReader::new(stream);
    loop {
        let Some(req) = read_request(&mut r, &s.stopped) else {
            return;
        };
        let req = replace(&req, s.addr.as_bytes(), b"<server>");
        let n = {
            let mut count = s.count.lock().unwrap();
            *count += 1;
            *count - 1
        };
        let reply = (s.script)(n, &String::from_utf8_lossy(&req));
        s.requests.lock().unwrap().push(req);
        let _ = writer.write_all(&reply.raw);
        let _ = writer.flush();
        match reply.after {
            After::Keep => continue,
            After::Hang => {
                let mut buf = [0u8; 4096];
                loop {
                    match r.get_mut().read(&mut buf) {
                        Ok(0) => break,
                        Ok(_) => {}
                        Err(e) if is_timeout(&e) => {
                            if s.stopped.load(Ordering::SeqCst) {
                                break;
                            }
                        }
                        Err(_) => break,
                    }
                }
            }
            After::Close => {}
        }
        let _ = writer.shutdown(Shutdown::Both);
        return;
    }
}

fn is_timeout(e: &std::io::Error) -> bool {
    matches!(
        e.kind(),
        std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut
    )
}

/// One line, waiting through read timeouts until the server stops.
fn read_line(r: &mut BufReader<TcpStream>, stopped: &AtomicBool) -> Option<Vec<u8>> {
    let mut line = Vec::new();
    loop {
        match r.read_until(b'\n', &mut line) {
            Ok(0) => return None,
            Ok(_) if line.ends_with(b"\n") => return Some(line),
            Ok(_) => {}
            Err(e) if is_timeout(&e) => {
                if stopped.load(Ordering::SeqCst) {
                    return None;
                }
            }
            Err(_) => return None,
        }
    }
}

fn read_exact(r: &mut BufReader<TcpStream>, buf: &mut [u8], stopped: &AtomicBool) -> bool {
    let mut got = 0;
    while got < buf.len() {
        match r.read(&mut buf[got..]) {
            Ok(0) => return false,
            Ok(n) => got += n,
            Err(e) if is_timeout(&e) => {
                if stopped.load(Ordering::SeqCst) {
                    return false;
                }
            }
            Err(_) => return false,
        }
    }
    true
}

fn read_request(r: &mut BufReader<TcpStream>, stopped: &AtomicBool) -> Option<Vec<u8>> {
    let first = read_line(r, stopped)?;
    let mut headers = Vec::new();
    let (mut length, mut chunked) = (0usize, false);
    loop {
        let h = read_line(r, stopped)?;
        let h = String::from_utf8_lossy(&h)
            .trim_end_matches(['\r', '\n'])
            .to_string();
        if h.is_empty() {
            break;
        }
        let (name, value) = h.split_once(':').unwrap_or((&h, ""));
        let (name, value) = (name.to_lowercase(), value.trim().to_string());
        match name.as_str() {
            "content-length" => length = value.parse().unwrap_or(0),
            "transfer-encoding" => chunked = value.contains("chunked"),
            _ => {}
        }
        headers.push(format!("{name}: {value}"));
    }
    let mut body = Vec::new();
    if chunked {
        loop {
            let size = read_line(r, stopped)?;
            let n = usize::from_str_radix(String::from_utf8_lossy(&size).trim(), 16).unwrap_or(0);
            let mut chunk = vec![0u8; n + 2];
            if !read_exact(r, &mut chunk, stopped) {
                return None;
            }
            if n == 0 {
                break;
            }
            body.extend_from_slice(&chunk[..n]);
        }
    } else if length > 0 {
        body = vec![0u8; length];
        if !read_exact(r, &mut body, stopped) {
            return None;
        }
    }
    headers.sort();
    let first = String::from_utf8_lossy(&first)
        .trim_end_matches(['\r', '\n'])
        .to_string();
    let mut out = format!("{first}\n{}\n\n", headers.join("\n")).into_bytes();
    out.extend_from_slice(&body);
    Some(out)
}

/// `b` with each `from` replaced by `to`.
pub(crate) fn replace(b: &[u8], from: &[u8], to: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(b.len());
    let mut i = 0;
    while i < b.len() {
        if !from.is_empty() && b[i..].starts_with(from) {
            out.extend_from_slice(to);
            i += from.len();
        } else {
            out.push(b[i]);
            i += 1;
        }
    }
    out
}
