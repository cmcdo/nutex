use std::{
    env, fs,
    io::{self, BufRead, BufReader, Read, Write},
    net::{TcpListener, TcpStream},
    os::unix::fs::{DirBuilderExt, OpenOptionsExt},
    path::{Path, PathBuf},
    process::{Child, ChildStdout, Command, Stdio},
    thread,
    time::{Duration, Instant},
};
type Result<T> = io::Result<T>;
fn err(s: &str) -> io::Error {
    io::Error::other(s)
}
fn nonce() -> Result<String> {
    let mut b = [0; 16];
    fs::File::open("/dev/urandom")?.read_exact(&mut b)?;
    Ok(format!("{:032x}", u128::from_le_bytes(b)))
}
struct Runtime(PathBuf);
impl Drop for Runtime {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}
fn unpack() -> Result<Runtime> {
    let path = env::var_os("XDG_CACHE_HOME")
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from(env::var_os("HOME").unwrap_or_default()).join(".cache"))
        .join("nutex-editor");
    fs::create_dir_all(&path)?;
    let path = path.canonicalize()?.join(nonce()?);
    fs::DirBuilder::new().mode(0o700).create(&path)?;
    let rt = Runtime(path);
    // Only the short-lived extractor faults the embedded binaries into memory.
    let status = Command::new(env::current_exe()?)
        .current_dir(&rt.0)
        .arg("--extract-runtime")
        .status()?;
    if !status.success() {
        return Err(err("Could not prepare the editor runtime"));
    }
    Ok(rt)
}

fn extract_runtime() -> Result<()> {
    macro_rules! payload {
        ($($name:literal),*) => {
            $(fs::OpenOptions::new()
                .write(true).create_new(true).mode(0o700)
                .open($name)?
                .write_all(include_bytes!(concat!(env!("PAYLOAD"), "/", $name)))?;)*
        }
    }
    payload!(
        "browser",
        "nb-network",
        "nb-gpu",
        "nb-renderer",
        "nutex",
        "preview"
    );
    Ok(())
}
struct Compiler {
    child: Child,
    output: BufReader<ChildStdout>,
    buffered: Option<String>,
}
impl Compiler {
    fn reply(&mut self, prefix: &str) -> Result<String> {
        loop {
            let mut line = String::new();
            if self.output.read_line(&mut line)? == 0 {
                return Err(err(
                    "Compiler exited. Check the TeX installation or network.",
                ));
            }
            if line.starts_with("error ") {
                return Err(err(line.trim()));
            }
            if line.starts_with(prefix) {
                return Ok(line);
            }
        }
    }

    // Only one file can be dirty. Never replay an old overlay after a save,
    // a file switch or an undo back to the original disk contents.
    fn rebuild(&mut self, overlay: Option<(&str, &str)>) -> Result<String> {
        if let Some(old) = self.buffered.take() {
            if overlay.map(|(name, _)| name) != Some(old.as_str()) {
                writeln!(self.child.stdin.as_mut().unwrap(), "drop {old}")?;
                self.reply("drop file=")?;
            }
        }
        if let Some((name, text)) = overlay {
            let input = self.child.stdin.as_mut().unwrap();
            writeln!(input, "put {name} {}", text.len())?;
            input.write_all(text.as_bytes())?;
            self.reply("put length=")?;
            self.buffered = Some(name.to_owned());
        }
        writeln!(self.child.stdin.as_mut().unwrap(), "build")?;
        self.reply("build status=")
    }
}
impl Drop for Compiler {
    fn drop(&mut self) {
        let _ = self.child.kill();
        let _ = self.child.wait();
    }
}
struct App {
    root: PathBuf,
    dir: PathBuf,
    main: Option<PathBuf>,
    open: Option<(PathBuf, String)>,
    compiler: Option<Compiler>,
    bin: PathBuf,
}
const LIMIT: u64 = 8 * 1024 * 1024;
fn source(p: &Path) -> bool {
    matches!(
        p.extension().and_then(|v| v.to_str()),
        Some("tex" | "bib" | "sty" | "cls" | "bst" | "txt" | "md")
    )
}
fn read(p: &Path) -> Result<String> {
    if !source(p) || !p.is_file() || p.metadata()?.len() > LIMIT {
        return Err(err("Not a supported text file (8 MiB limit)"));
    }
    fs::read_to_string(p)
}
impl App {
    fn child(&self, name: &str) -> Result<PathBuf> {
        if name.starts_with('.') || name.contains('/') || name.contains(char::is_control) {
            return Err(err("Invalid name"));
        }
        let p = self.dir.join(name);
        if p.is_symlink() || !self.dir.canonicalize()?.starts_with(&self.root) {
            return Err(err("Outside project"));
        }
        Ok(p)
    }
    fn list(&self) -> Result<String> {
        let mut files = vec![];
        for item in fs::read_dir(&self.dir)? {
            let e = item?;
            let Ok(name) = e.file_name().into_string() else {
                continue;
            };
            if name.starts_with('.') || name.contains(char::is_control) {
                continue;
            }
            let ty = e.file_type()?;
            if ty.is_dir() {
                files.push(format!("d{name}"))
            } else if ty.is_file() && source(&e.path()) {
                files.push(format!("f{name}"))
            }
        }
        files.sort();
        let mut rows = vec![
            self.dir.display().to_string(),
            self.main
                .as_ref()
                .map(|p| p.display().to_string())
                .unwrap_or_default(),
        ];
        if self.dir != self.root {
            rows.push("d..".into())
        }
        rows.extend(files);
        Ok(rows.join("\n"))
    }
    fn build(&mut self, live: Option<&str>) -> Result<String> {
        let p = self
            .main
            .as_ref()
            .ok_or(err("Choose a main .tex file first"))?;
        if p.canonicalize()? != *p || !p.is_file() {
            return Err(err("Main file moved"));
        }
        let now = Instant::now();
        let overlay = if let Some(text) = live {
            let (path, _) = self.open.as_ref().ok_or(err("No file open"))?;
            let name = path
                .strip_prefix(p.parent().unwrap())
                .ok()
                .and_then(Path::to_str)
                .ok_or(err(
                    "Live preview requires a file inside the main document folder",
                ))?;
            if name.len() > 200 || name.bytes().any(|b| b <= 32 || b == 127) {
                return Err(err("Live preview requires short file names without spaces"));
            }
            Some((name, text))
        } else {
            None
        };
        let status = if let Some(mut c) = self.compiler.take() {
            let status = c.rebuild(overlay)?;
            self.compiler = Some(c);
            status
        } else {
            let mut child = Command::new(self.bin.join("nutex"))
                .current_dir(p.parent().unwrap())
                .args(["serve", "--no-session", "--build-timeout", "60000"])
                .arg(Path::new(".").join(p.file_name().unwrap()))
                .stdin(Stdio::piped())
                .stdout(Stdio::piped())
                .spawn()?;
            let output = BufReader::new(child.stdout.take().unwrap());
            let mut c = Compiler {
                child,
                output,
                buffered: None,
            };
            let mut status = c.reply("build status=")?;
            if overlay.is_some() {
                status = c.rebuild(overlay)?;
            }
            self.compiler = Some(c);
            status
        };
        if !status.starts_with("build status=0 committed=1") {
            let log = fs::read_to_string(p.with_extension("log.failed")).unwrap_or_default();
            return Err(err(log
                .lines()
                .find(|l| l.starts_with('!'))
                .unwrap_or("Build failed; see .log.failed")));
        }
        let ms = now.elapsed().as_secs_f64() * 1000.;
        let pdf = p.with_extension("pdf");
        if pdf.is_symlink() || !pdf.is_file() {
            return Err(err("No PDF available"));
        }
        let sizes = Command::new(self.bin.join("preview"))
            .arg(pdf)
            .arg("sizes")
            .output()?;
        if !sizes.status.success() {
            return Err(err(
                "Cannot read PDF page sizes. Check Poppler installation.",
            ));
        }
        Ok(format!(
            "Built in {ms:.1} ms\n{}",
            String::from_utf8_lossy(&sizes.stdout)
        ))
    }
    fn action(&mut self, op: &str, data: &str) -> Result<String> {
        match op {
            "list" => self.list(),
            "dir" => {
                let d = if data == ".." {
                    self.dir.parent().unwrap_or(&self.dir).to_owned()
                } else {
                    self.child(data)?
                }
                .canonicalize()?;
                if !d.starts_with(&self.root) || !d.is_dir() {
                    return Err(err("Outside project"));
                }
                self.dir = d;
                self.list()
            }
            "open" | "new" | "start" => {
                let p = if op == "start" {
                    let Some(p) = self.main.clone() else {
                        return Ok(String::new());
                    };
                    p
                } else {
                    self.child(data)?
                };
                if op == "new" {
                    if !source(&p) {
                        return Err(err("Use a .tex, .bib or text file"));
                    }
                    fs::File::create_new(&p)?;
                }
                let text = read(&p)?;
                self.open = Some((p.clone(), text.clone()));
                Ok(format!("{}\n{text}", p.display()))
            }
            "main" => {
                let (p, _) = self.open.as_ref().ok_or(err("Open a document first"))?;
                if p.extension().unwrap() != "tex" {
                    return Err(err("Select a .tex file"));
                }
                self.compiler = None;
                self.main = Some(p.clone());
                self.list()
            }
            "save" => {
                let (p, old) = self.open.as_mut().ok_or(err("No file open"))?;
                if p.canonicalize()? != *p || read(p)? != *old {
                    return Err(err("File changed on disk. Your edits have not been saved."));
                }
                if old != data {
                    let tmp = p.with_file_name(format!(".nutex-{}", nonce()?));
                    let f = fs::OpenOptions::new()
                        .write(true)
                        .create_new(true)
                        .mode(0o600)
                        .open(&tmp)?;
                    let write = || -> Result<()> {
                        (&f).write_all(data.as_bytes())?;
                        f.set_permissions(p.metadata()?.permissions())?;
                        f.sync_all()?;
                        fs::rename(&tmp, &*p)
                    };
                    if let Err(e) = write() {
                        let _ = fs::remove_file(tmp);
                        return Err(e);
                    }
                    *old = data.to_string();
                }
                Ok("Saved".into())
            }
            "build" => self.build(None),
            "live" => self.build(Some(data)),
            _ => Err(err("Unknown action")),
        }
    }
}
fn reply(s: &mut TcpStream, status: &str, mime: &str, body: &[u8]) -> Result<()> {
    write!(s,"HTTP/1.1 {status}\r\nContent-Type: {mime}\r\nContent-Length: {}\r\nConnection: close\r\nCache-Control: no-store\r\nReferrer-Policy: no-referrer\r\nContent-Security-Policy: default-src 'self'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; frame-ancestors 'none'\r\n\r\n",body.len())?;
    s.write_all(body)
}
fn handle(mut s: TcpStream, app: &mut App, host: &str, prefix: &str) -> Result<()> {
    s.set_read_timeout(Some(Duration::from_secs(3)))?;
    s.set_write_timeout(Some(Duration::from_secs(5)))?;
    let mut input = BufReader::new(&s);
    let mut head = String::new();
    while !head.ends_with("\r\n\r\n") {
        if head.len() > 16384 || input.by_ref().take(16384).read_line(&mut head)? == 0 {
            return Ok(());
        }
    }
    let mut lines = head.lines();
    let mut req = lines.next().unwrap().split_whitespace();
    let method = req.next();
    let path = req.next().unwrap_or("");
    let mut len = 0;
    let mut valid = false;
    for line in lines {
        if let Some((key, v)) = line.split_once(':') {
            if key.eq_ignore_ascii_case("host") {
                valid = v.trim() == host
            }
            if key.eq_ignore_ascii_case("content-length") {
                len = v.trim().parse().unwrap_or(LIMIT + 1)
            }
            if key.eq_ignore_ascii_case("origin") && v.trim() != format!("http://{host}") {
                return Ok(());
            }
        }
    }
    if len > LIMIT {
        return reply(
            &mut s,
            "413 Payload Too Large",
            "text/plain",
            b"File exceeds 8 MiB",
        );
    }
    if !valid || !path.starts_with(prefix) {
        return reply(&mut s, "403 Forbidden", "text/plain", b"Denied");
    }
    let op = &path[prefix.len()..];
    if method == Some("GET") && op.is_empty() {
        return reply(
            &mut s,
            "200 OK",
            "text/html; charset=utf-8",
            include_bytes!("app.html"),
        );
    }
    if method == Some("GET") && op.starts_with("page/") {
        if let (Some(main), Ok(n)) = (&app.main, op[5..].split('?').next().unwrap().parse::<u16>())
        {
            let width = op
                .split_once("?w=")
                .and_then(|(_, args)| args.split('&').next()?.parse::<u16>().ok())
                .unwrap_or(1250)
                .clamp(64, 3072);
            let pdf = main.with_extension("pdf");
            if !pdf.is_symlink() && pdf.is_file() {
                let out = Command::new(app.bin.join("preview"))
                    .arg(pdf)
                    .arg(n.to_string())
                    .arg(width.to_string())
                    .output()?;
                if out.status.success() {
                    return reply(&mut s, "200 OK", "image/png", &out.stdout);
                }
            }
        }
        return reply(&mut s, "404 Not Found", "text/plain", b"No page");
    }
    if method != Some("POST") {
        return reply(&mut s, "404 Not Found", "text/plain", b"Unknown");
    }
    let mut data = vec![0; len as usize];
    input.read_exact(&mut data)?;
    let data = std::str::from_utf8(&data).map_err(|_| err("UTF-8 required"))?;
    match app.action(op, data) {
        Ok(v) => reply(&mut s, "200 OK", "text/plain; charset=utf-8", v.as_bytes()),
        Err(e) => reply(
            &mut s,
            "400 Bad Request",
            "text/plain",
            e.to_string().as_bytes(),
        ),
    }
}
fn main() -> Result<()> {
    if env::args_os()
        .nth(1)
        .is_some_and(|a| a == "--extract-runtime")
    {
        return extract_runtime();
    }
    let path = env::args_os()
        .nth(1)
        .map(PathBuf::from)
        .or_else(|| env::var_os("HOME").map(PathBuf::from))
        .unwrap_or(env::current_dir()?)
        .canonicalize()?;
    let mut main = None;
    let root = if path.is_dir() {
        path
    } else {
        let parent = path.parent().unwrap().to_owned();
        if path.extension().is_none_or(|e| e != "tex") {
            return Err(err("Pass a directory or .tex file"));
        }
        main = Some(path);
        parent
    };
    if main.is_none() && root.join("main.tex").is_file() && !root.join("main.tex").is_symlink() {
        main = Some(root.join("main.tex"))
    }
    let rt = unpack()?;
    let mut app = App {
        dir: root.clone(),
        root,
        main,
        open: None,
        compiler: None,
        bin: rt.0.clone(),
    };
    let listener = TcpListener::bind("127.0.0.1:0")?;
    let host = listener.local_addr()?.to_string();
    let prefix = format!("/{}/", nonce()?);
    let mut window = Command::new(rt.0.join("browser"))
        .arg("--app")
        .arg(format!("http://{host}{prefix}"))
        .spawn()?;
    // Block for a request instead of polling every 15 ms. Closing the window
    // wakes the listener even when the editor has been idle for hours.
    let addr = listener.local_addr()?;
    let (done, status) = std::sync::mpsc::channel();
    thread::spawn(move || {
        let _ = done.send(window.wait());
        let _ = TcpStream::connect(addr);
    });
    loop {
        let (s, _) = listener.accept()?;
        if let Ok(exit) = status.try_recv() {
            if !exit?.success() {
                return Err(err("Helios exited unsuccessfully"));
            }
            break;
        }
        if let Err(e) = handle(s, &mut app, &host, &prefix) {
            eprintln!("{e}")
        }
    }
    Ok(())
}
