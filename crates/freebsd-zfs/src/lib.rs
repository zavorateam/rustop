//! Shell-free FreeBSD ZFS telemetry used by the legacy btop UI.
#![deny(unsafe_op_in_unsafe_fn)]
#![deny(unused_must_use)]

use std::collections::BTreeMap;
use std::fmt::Write as _;
use std::io::Read;
use std::os::unix::process::CommandExt;
use std::path::Path;
use std::process::{Child, Command, Stdio};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

const MAX_COMMAND_OUTPUT: usize = 256 * 1024;
const MAX_POOL_INPUT: usize = 16 * 1024;
const MAX_SANITIZE_INPUT: usize = 64 * 1024;
const MAX_FFI_OUTPUT: usize = 1024 * 1024;
const MAX_WORKERS: usize = 8;
const COMMAND_TIMEOUT: Duration = Duration::from_secs(8);
const SIGKILL: i32 = 9;

unsafe extern "C" {
    fn kill(pid: i32, signal: i32) -> i32;
}

#[derive(Debug, Default, PartialEq, Eq)]
struct DatasetStats {
    name: String,
    read: u64,
    written: u64,
}

fn valid_pool_name(name: &str) -> bool {
    !name.is_empty()
        && name
            .bytes()
            .all(|byte| byte.is_ascii_alphanumeric() || matches!(byte, b'_' | b'-' | b'.'))
}

fn encode_pool_name(name: &str) -> Option<String> {
    if !valid_pool_name(name) {
        return None;
    }
    Some(name.replace('.', "%25"))
}

fn valid_encoded_pool_name(name: &str) -> bool {
    let bytes = name.as_bytes();
    let mut offset = 0;
    while offset < bytes.len() {
        if bytes[offset] == b'%' {
            if bytes.get(offset..offset + 3) != Some(b"%25") {
                return false;
            }
            offset += 3;
        } else if bytes[offset].is_ascii_alphanumeric() || matches!(bytes[offset], b'_' | b'-') {
            offset += 1;
        } else {
            return false;
        }
    }
    !bytes.is_empty()
}

fn run_bounded(program: &str, args: &[&str]) -> Result<Vec<u8>, ()> {
    run_bounded_with_timeout(program, args, COMMAND_TIMEOUT)
}

fn terminate_process_group(child: &mut Child) {
    // Call only before try_wait() has returned Some(status): that call reaps
    // the group leader, after which its numeric PGID could eventually be reused.
    if let Ok(process_group) = i32::try_from(child.id()) {
        // The child is started in a dedicated process group, so this also
        // terminates descendants that inherited the captured stdout pipe.
        unsafe {
            let _ = kill(-process_group, SIGKILL);
        }
    }
    let _ = child.kill();
    let _ = child.wait();
}

fn join_reader_after_termination(reader: Option<JoinHandle<(Vec<u8>, bool)>>) {
    if let Some(reader) = reader {
        let join_deadline = Instant::now() + Duration::from_millis(100);
        while !reader.is_finished() && Instant::now() < join_deadline {
            thread::sleep(Duration::from_millis(1));
        }
        if reader.is_finished() {
            let _ = reader.join();
        }
    }
}

fn run_bounded_with_timeout(
    program: &str,
    args: &[&str],
    timeout: Duration,
) -> Result<Vec<u8>, ()> {
    let deadline = Instant::now().checked_add(timeout).ok_or(())?;
    let mut command = Command::new(program);
    command
        .args(args)
        .env_clear()
        .env("LC_ALL", "C")
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .process_group(0);
    let mut child = command.spawn().map_err(|_| ())?;

    let Some(stdout) = child.stdout.take() else {
        terminate_process_group(&mut child);
        return Err(());
    };

    // Drain stdout concurrently so a command cannot block while its pipe fills.
    let reader = thread::Builder::new().spawn(move || {
        let mut output = Vec::with_capacity(4096);
        let result = stdout
            .take((MAX_COMMAND_OUTPUT + 1) as u64)
            .read_to_end(&mut output);
        (output, result.is_ok())
    });
    let reader = match reader {
        Ok(reader) => reader,
        Err(_) => {
            terminate_process_group(&mut child);
            return Err(());
        }
    };

    let mut reader = Some(reader);
    let mut output: Option<Vec<u8>> = None;

    loop {
        if reader.as_ref().is_some_and(thread::JoinHandle::is_finished) {
            let handle = reader.take().ok_or(())?;
            let (bytes, read_ok) = match handle.join() {
                Ok(result) => result,
                Err(_) => {
                    terminate_process_group(&mut child);
                    return Err(());
                }
            };
            if !read_ok || bytes.len() > MAX_COMMAND_OUTPUT {
                // The child has not been reaped yet: reader completion is the
                // first point at which try_wait() is permitted in this loop.
                terminate_process_group(&mut child);
                return Err(());
            }
            output = Some(bytes);
        }

        // Do not reap the group leader while a reader may still be waiting on
        // stdout inherited by a descendant. Keeping it unreaped anchors the
        // process-group ID until a timeout can safely terminate that group.
        if output.is_some() {
            match child.try_wait() {
                Ok(Some(status)) => {
                    let bytes = output.take().ok_or(())?;
                    if status.success() && Instant::now() < deadline {
                        return Ok(bytes);
                    }
                    return Err(());
                }
                Ok(None) => {}
                // Another SIGCHLD reaper may own this child; without proof
                // that the PGID is still anchored, signaling it is unsafe.
                Err(_) => return Err(()),
            }
        }

        if Instant::now() >= deadline {
            terminate_process_group(&mut child);
            join_reader_after_termination(reader.take());
            return Err(());
        }

        thread::sleep(Duration::from_millis(10));
    }
}

fn zpool_executable(has_ports_install: bool) -> &'static str {
    if has_ports_install {
        "/usr/local/sbin/zpool"
    } else {
        "/sbin/zpool"
    }
}

fn list_pools() -> Result<Vec<u8>, ()> {
    let has_ports_zpool = Path::new("/usr/local/sbin/zpool").is_file();
    let output = run_bounded(
        zpool_executable(has_ports_zpool),
        &["list", "-H", "-o", "name"],
    )?;
    let names = std::str::from_utf8(&output).map_err(|_| ())?;
    let mut encoded = String::with_capacity(names.len());

    for name in names.lines().map(str::trim).filter(|name| !name.is_empty()) {
        let name = encode_pool_name(name).ok_or(())?;
        if encoded.len().saturating_add(name.len() + 1) > MAX_FFI_OUTPUT {
            return Err(());
        }
        encoded.push_str(&name);
        encoded.push('\n');
    }

    Ok(encoded.into_bytes())
}

fn valid_dataset_name(name: &str) -> bool {
    !name.is_empty() && !name.bytes().any(|byte| byte.is_ascii_control())
}

fn parse_dataset_stats(output: &str) -> Result<Vec<DatasetStats>, ()> {
    #[derive(Default)]
    struct PartialDatasetStats {
        name: Option<String>,
        read: Option<u64>,
        written: Option<u64>,
    }

    // sysctl emits each kstat leaf as a separate fully qualified MIB. The
    // field order is not a record boundary: dataset_name may appear before
    // nread/nwritten, so group fields by the complete objset MIB prefix.
    let mut datasets = BTreeMap::<String, PartialDatasetStats>::new();

    for line in output.lines() {
        let Some((mib, value)) = line.split_once(": ") else {
            continue;
        };
        let Some((objset_prefix, field)) = mib.rsplit_once('.') else {
            continue;
        };
        if !objset_prefix.contains(".dataset.objset-") {
            continue;
        }
        if !matches!(field, "nread" | "nwritten" | "dataset_name") {
            continue;
        }
        let value = value.trim();
        let dataset = datasets.entry(objset_prefix.to_owned()).or_default();

        match field {
            "nread" => {
                if dataset
                    .read
                    .replace(value.parse().map_err(|_| ())?)
                    .is_some()
                {
                    return Err(());
                }
            }
            "nwritten" => {
                if dataset
                    .written
                    .replace(value.parse().map_err(|_| ())?)
                    .is_some()
                {
                    return Err(());
                }
            }
            "dataset_name" => {
                if !valid_dataset_name(value) {
                    return Err(());
                }
                if dataset.name.replace(value.to_owned()).is_some() {
                    return Err(());
                }
            }
            _ => unreachable!("unknown kstat leaves are filtered above"),
        }
    }

    datasets
        .into_values()
        .map(|dataset| {
            Ok(DatasetStats {
                name: dataset.name.ok_or(())?,
                read: dataset.read.ok_or(())?,
                written: dataset.written.ok_or(())?,
            })
        })
        .collect()
}

fn collect_pool(pool: &str) -> Result<Vec<DatasetStats>, ()> {
    if !valid_encoded_pool_name(pool) {
        return Err(());
    }
    let mib = format!("kstat.zfs.{pool}.dataset");
    let output = run_bounded("/sbin/sysctl", &[&mib])?;
    let output = String::from_utf8(output).map_err(|_| ())?;
    parse_dataset_stats(&output)
}

fn decimal_len(mut value: u64) -> usize {
    let mut digits = 1;
    while value >= 10 {
        value /= 10;
        digits += 1;
    }
    digits
}

fn collect_all(pools: &[&str]) -> Result<Vec<u8>, ()> {
    let worker_count = thread::available_parallelism()
        .map(|count| count.get())
        .unwrap_or(1)
        .clamp(1, MAX_WORKERS);
    let mut output = String::with_capacity(4096);
    let mut successful_pools = 0;

    for chunk in pools.chunks(worker_count) {
        let results = if chunk.len() == 1 {
            vec![collect_pool(chunk[0])]
        } else {
            thread::scope(|scope| {
                let handles = chunk
                    .iter()
                    .map(|pool| scope.spawn(move || collect_pool(pool)))
                    .collect::<Vec<_>>();

                handles
                    .into_iter()
                    .map(|handle| handle.join().unwrap_or(Err(())))
                    .collect::<Vec<_>>()
            })
        };

        for result in results {
            let Ok(datasets) = result else {
                continue;
            };
            successful_pools += 1;

            for dataset in datasets {
                let row_len = dataset
                    .name
                    .len()
                    .saturating_add(1)
                    .saturating_add(decimal_len(dataset.read))
                    .saturating_add(1)
                    .saturating_add(decimal_len(dataset.written))
                    .saturating_add(1);
                if output.len().saturating_add(row_len) > MAX_FFI_OUTPUT {
                    return Err(());
                }
                writeln!(
                    &mut output,
                    "{}\t{}\t{}",
                    dataset.name, dataset.read, dataset.written
                )
                .map_err(|_| ())?;
            }
        }
    }

    if !pools.is_empty() && successful_pools == 0 {
        return Err(());
    }

    Ok(output.into_bytes())
}

#[derive(Clone, Copy)]
enum TerminalState {
    Ground,
    Escape,
    Csi,
    StringSequence,
    StringEscape,
}

fn is_bidi_control(character: char) -> bool {
    matches!(
        character as u32,
        0x061C | 0x200E | 0x200F | 0x202A..=0x202E | 0x2066..=0x206F
    )
}

fn is_invisible_format_control(character: char) -> bool {
    matches!(
        character as u32,
        0x00AD | 0x180E | 0x200B | 0x2060 | 0x2061..=0x2065 | 0xFEFF
            | 0xFFF9..=0xFFFB | 0xE0000..=0xE007F
    )
}

fn sanitize_character(
    character: char,
    valid: bool,
    replacement: char,
    state: &mut TerminalState,
    output: &mut String,
) {
    *state = match *state {
        TerminalState::Ground => match character {
            '\u{001B}' => TerminalState::Escape,
            '\u{009B}' => TerminalState::Csi,
            '\u{0090}' | '\u{0098}' | '\u{009D}' | '\u{009E}' | '\u{009F}' => {
                TerminalState::StringSequence
            }
            '\u{009C}' => TerminalState::Ground,
            value if is_bidi_control(value) || is_invisible_format_control(value) => {
                TerminalState::Ground
            }
            value if !valid || value.is_control() || matches!(value, '\u{2028}' | '\u{2029}') => {
                output.push(replacement);
                TerminalState::Ground
            }
            value => {
                output.push(value);
                TerminalState::Ground
            }
        },
        TerminalState::Escape => match character {
            '[' => TerminalState::Csi,
            ']' | 'P' | 'X' | '^' | '_' => TerminalState::StringSequence,
            '\u{001B}' => TerminalState::Escape,
            value if ('\u{0020}'..='\u{002F}').contains(&value) => TerminalState::Escape,
            _ => TerminalState::Ground,
        },
        TerminalState::Csi => {
            if ('\u{0040}'..='\u{007E}').contains(&character) {
                TerminalState::Ground
            } else if character == '\u{001B}' {
                TerminalState::Escape
            } else {
                TerminalState::Csi
            }
        }
        TerminalState::StringSequence => {
            if character == '\u{0007}' || character == '\u{009C}' {
                TerminalState::Ground
            } else if character == '\u{001B}' {
                TerminalState::StringEscape
            } else {
                TerminalState::StringSequence
            }
        }
        TerminalState::StringEscape => {
            if character == '\\' {
                TerminalState::Ground
            } else if character == '\u{001B}' {
                TerminalState::StringEscape
            } else {
                TerminalState::StringSequence
            }
        }
    };
}

fn sanitize_terminal_text(input: &[u8], replacement: u8) -> Vec<u8> {
    let replacement = if (0x20..=0x7E).contains(&replacement) {
        char::from(replacement)
    } else {
        ' '
    };
    let mut output = String::with_capacity(input.len());
    let mut state = TerminalState::Ground;
    let mut offset = 0;

    // Match the C++ decoder's byte-at-a-time recovery: each malformed byte is
    // replaced independently instead of collapsing a malformed sequence into
    // one lossy replacement character.
    while offset < input.len() {
        match std::str::from_utf8(&input[offset..]) {
            Ok(valid) => {
                for character in valid.chars() {
                    sanitize_character(character, true, replacement, &mut state, &mut output);
                }
                break;
            }
            Err(error) => {
                let valid_len = error.valid_up_to();
                if valid_len > 0 {
                    let valid = std::str::from_utf8(&input[offset..offset + valid_len])
                        .expect("valid_up_to identifies a valid UTF-8 prefix");
                    for character in valid.chars() {
                        sanitize_character(character, true, replacement, &mut state, &mut output);
                    }
                    offset += valid_len;
                }
                sanitize_character('\u{FFFD}', false, replacement, &mut state, &mut output);
                offset += 1;
            }
        }
    }

    output.into_bytes()
}

fn copy_to_ffi_buffer(destination: *mut u8, capacity: usize, data: &[u8]) -> isize {
    if data.len() > capacity || (!data.is_empty() && destination.is_null()) {
        return -2;
    }
    if !data.is_empty() {
        // The caller supplies a writable buffer of at least `capacity` bytes.
        unsafe {
            std::ptr::copy_nonoverlapping(data.as_ptr(), destination, data.len());
        }
    }
    isize::try_from(data.len()).unwrap_or(-2)
}

/// Sanitizes untrusted UTF-8 text before it is written to a terminal.
///
/// # Safety
/// When input_len is nonzero, input must point to a readable region of at
/// least input_len bytes. When capacity is nonzero, destination must point to
/// a writable region of at least capacity bytes. The input and destination
/// regions must not overlap.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rustop_terminal_sanitize(
    input: *const u8,
    input_len: usize,
    replacement: u8,
    destination: *mut u8,
    capacity: usize,
) -> isize {
    std::panic::catch_unwind(|| {
        if input_len > MAX_SANITIZE_INPUT || (input_len > 0 && input.is_null()) {
            return -2;
        }
        let input_bytes: &[u8] = if input_len == 0 {
            &[]
        } else {
            // The caller supplies a readable buffer of at least input_len bytes.
            unsafe { std::slice::from_raw_parts(input, input_len) }
        };
        if std::str::from_utf8(input_bytes).is_err() {
            return -2;
        }
        let output = sanitize_terminal_text(input_bytes, replacement);
        copy_to_ffi_buffer(destination, capacity, &output)
    })
    .unwrap_or(-1)
}

/// Lists validated, percent-encoded ZFS pool names as newline-separated UTF-8.
///
/// Returns the byte count, -1 on collection failure, or -2 when the output
/// buffer is invalid or too small.
///
/// # Safety
/// When `capacity` is nonzero, `destination` must point to a writable region
/// containing at least `capacity` bytes. A null pointer is accepted only when
/// the backend has no bytes to write.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rustop_freebsd_zfs_list_pools(
    destination: *mut u8,
    capacity: usize,
) -> isize {
    std::panic::catch_unwind(|| match list_pools() {
        Ok(data) => copy_to_ffi_buffer(destination, capacity, &data),
        Err(()) => -1,
    })
    .unwrap_or(-1)
}

/// Collects ZFS dataset counters for newline-separated pool names.
///
/// Output rows are UTF-8 TSV: dataset name, bytes read, bytes written.
/// Returns the byte count, -1 on collection failure, or -2 for invalid or
/// oversized input/output buffers.
///
/// # Safety
/// When `pools_len` is nonzero, `pools` must point to a readable region of at
/// least `pools_len` bytes. When `capacity` is nonzero, `destination` must
/// point to a writable region of at least `capacity` bytes. The input and
/// destination regions must not overlap.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rustop_freebsd_zfs_collect(
    pools: *const u8,
    pools_len: usize,
    destination: *mut u8,
    capacity: usize,
) -> isize {
    std::panic::catch_unwind(|| {
        if pools_len > MAX_POOL_INPUT || (pools_len > 0 && pools.is_null()) {
            return -2;
        }
        let pool_bytes: &[u8] = if pools_len == 0 {
            &[]
        } else {
            // The caller supplies a readable buffer of at least `pools_len` bytes.
            unsafe { std::slice::from_raw_parts(pools, pools_len) }
        };
        let pool_text = match std::str::from_utf8(pool_bytes) {
            Ok(text) => text,
            Err(_) => return -2,
        };
        let pool_names = pool_text
            .lines()
            .filter(|pool| !pool.is_empty())
            .collect::<Vec<_>>();

        match collect_all(&pool_names) {
            Ok(data) => copy_to_ffi_buffer(destination, capacity, &data),
            Err(()) => -1,
        }
    })
    .unwrap_or(-1)
}

#[cfg(test)]
mod tests {
    use super::{
        DatasetStats, SIGKILL, encode_pool_name, kill, parse_dataset_stats,
        run_bounded_with_timeout, rustop_terminal_sanitize, sanitize_terminal_text,
        valid_encoded_pool_name, valid_pool_name, zpool_executable,
    };
    use std::thread;
    use std::time::{Duration, Instant};

    #[test]
    fn removes_terminal_control_sequences_and_bidi_controls() {
        let input = concat!(
            "plain",
            "\u{001B}[31mred\u{001B}[0m",
            "\u{001B}]52;c;clipboard\u{0007}",
            "tail",
            "\u{009B}2J",
            "\n",
            "\u{202E}",
            "done",
        );
        let output = sanitize_terminal_text(input.as_bytes(), b' ');
        assert_eq!(String::from_utf8(output).unwrap(), "plainredtail done");
    }

    #[test]
    fn discards_unterminated_terminal_sequences_and_replaces_invalid_utf8() {
        let output = sanitize_terminal_text(b"safe\x1B]52;clipboard", b' ');
        assert_eq!(String::from_utf8(output).unwrap(), "safe");

        let output = sanitize_terminal_text(&[b'a', 0xFF, b'\n', 0x1B, b'[', b'2', b'J'], b'\x1B');
        assert_eq!(String::from_utf8(output).unwrap(), "a  ");

        let output = sanitize_terminal_text(b"a\xE0\x80\x80b\xF4\x90\x80\x80c", b' ');
        assert_eq!(String::from_utf8(output).unwrap(), "a   b    c");

        let output = sanitize_terminal_text(b"left\x1B(\xFFright", b' ');
        assert_eq!(String::from_utf8(output).unwrap(), "leftright");
    }

    #[test]
    fn removes_invisible_format_controls_and_terminal_line_separators() {
        let output = sanitize_terminal_text(
            "safe\u{00AD}\u{180E}\u{200B}\u{2060}\u{2061}\u{2062}\u{2063}\u{2064}\u{2065}\u{FEFF}\u{FFF9}\u{FFFA}\u{FFFB}\u{E0001}\u{E0020}\u{E007F}hidden\u{2028}line\u{2029}paragraph".as_bytes(),
            b' ',
        );
        assert_eq!(
            String::from_utf8(output).unwrap(),
            "safehidden line paragraph"
        );

        let output = sanitize_terminal_text(b"left\x1B(Bright", b' ');
        assert_eq!(String::from_utf8(output).unwrap(), "leftright");
    }

    #[test]
    fn ffi_rejects_invalid_utf8_and_small_output_buffers_without_partial_writes() {
        for invalid in [
            &[0xFF][..],
            &[0xE0, 0x80, 0x80][..],
            &[0xE2, 0x82][..],
            &[0x80][..],
        ] {
            let mut destination = [0xAA; 8];
            let result = unsafe {
                rustop_terminal_sanitize(
                    invalid.as_ptr(),
                    invalid.len(),
                    b' ',
                    destination.as_mut_ptr(),
                    destination.len(),
                )
            };
            assert_eq!(result, -2);
            assert_eq!(destination, [0xAA; 8]);
        }

        let valid = b"safe\ntext";
        let mut small_destination = [0xBB; 4];
        let result = unsafe {
            rustop_terminal_sanitize(
                valid.as_ptr(),
                valid.len(),
                b' ',
                small_destination.as_mut_ptr(),
                small_destination.len(),
            )
        };
        assert_eq!(result, -2);
        assert_eq!(small_destination, [0xBB; 4]);
    }

    #[test]
    fn terminates_commands_that_exceed_the_deadline() {
        let started = Instant::now();
        let result = run_bounded_with_timeout("/bin/sleep", &["2"], Duration::from_millis(75));

        assert!(result.is_err());
        assert!(started.elapsed() < Duration::from_secs(1));
    }

    #[test]
    fn terminates_descendants_that_keep_stdout_open_after_parent_exit() {
        let pid_file =
            std::env::temp_dir().join(format!("rustop-descendant-{}.pid", std::process::id()));
        let pid_file = pid_file.to_string_lossy().into_owned();
        let _ = std::fs::remove_file(&pid_file);
        let started = Instant::now();
        let result = run_bounded_with_timeout(
            "/bin/sh",
            &[
                "-c",
                "/bin/sleep 5 & echo $! > \"$1\"; exit 0",
                "sh",
                &pid_file,
            ],
            Duration::from_millis(75),
        );

        assert!(result.is_err());
        assert!(started.elapsed() < Duration::from_secs(1));

        let descendant_pid = std::fs::read_to_string(&pid_file)
            .expect("shell must record its background child's PID")
            .trim()
            .parse::<i32>()
            .expect("background child PID must be numeric");
        let reap_deadline = Instant::now() + Duration::from_secs(1);
        let mut descendant_exists = true;
        while Instant::now() < reap_deadline {
            let result = unsafe { kill(descendant_pid, 0) };
            if result == -1 && std::io::Error::last_os_error().raw_os_error() == Some(3) {
                descendant_exists = false;
                break;
            }
            thread::sleep(Duration::from_millis(10));
        }
        if descendant_exists {
            unsafe {
                let _ = kill(descendant_pid, SIGKILL);
            }
        }
        let _ = std::fs::remove_file(&pid_file);
        assert!(
            !descendant_exists,
            "background child survived process-group cleanup"
        );
    }

    #[test]
    fn selects_base_or_ports_zpool_path() {
        assert_eq!(zpool_executable(false), "/sbin/zpool");
        assert_eq!(zpool_executable(true), "/usr/local/sbin/zpool");
    }

    #[test]
    fn encodes_pool_separator_without_accepting_shell_syntax() {
        assert_eq!(
            encode_pool_name("tank.archive"),
            Some("tank%25archive".to_owned())
        );
        assert!(encode_pool_name("tank;id").is_none());
        assert!(encode_pool_name("tank/child").is_none());
        assert!(encode_pool_name("tank%25archive").is_none());
        assert!(!valid_pool_name(""));
        assert!(valid_encoded_pool_name("tank%25archive"));
        assert!(!valid_encoded_pool_name("tank%2Farchive"));
        assert!(!valid_encoded_pool_name("tank.archive"));
    }

    #[test]
    fn parses_multiple_dataset_records() {
        let input = concat!(
            // Unknown kstat leaves must not create incomplete records.
            "kstat.zfs.tank.dataset.objset-0xdead.checksum: 42\n",
            "kstat.zfs.tank.dataset.objset-0x10b.creation: 99\n",
            // FreeBSD's documented example lists dataset_name after counters.
            "kstat.zfs.tank.dataset.objset-0x10b.dataset_name: tank/home\n",
            // Interleave records and shuffle field order to prove grouping is
            // based on the full objset prefix, not adjacency or leaf order.
            "kstat.zfs.tank.dataset.objset-0x10c.nwritten: 9\n",
            "kstat.zfs.tank.dataset.objset-0x10b.nwritten: 456\n",
            "kstat.zfs.tank.dataset.objset-0x10c.dataset_name: tank/var\n",
            "kstat.zfs.tank.dataset.objset-0x10b.nread: 123\n",
            "kstat.zfs.tank.dataset.objset-0x10c.nread: 7\n",
        );

        assert_eq!(
            parse_dataset_stats(input).unwrap(),
            vec![
                DatasetStats {
                    name: "tank/home".to_owned(),
                    read: 123,
                    written: 456,
                },
                DatasetStats {
                    name: "tank/var".to_owned(),
                    read: 7,
                    written: 9,
                },
            ]
        );
    }

    #[test]
    fn rejects_incomplete_malformed_and_duplicate_dataset_leaves() {
        // A missing counter or dataset name must not silently produce a
        // partial record (or shift counters onto a neighboring dataset).
        assert!(
            parse_dataset_stats(concat!(
                "kstat.zfs.tank.dataset.objset-0x10b.dataset_name: tank/home\n",
                "kstat.zfs.tank.dataset.objset-0x10b.nread: 123\n",
            ))
            .is_err()
        );
        assert!(
            parse_dataset_stats(concat!(
                "kstat.zfs.tank.dataset.objset-0x10b.nread: 123\n",
                "kstat.zfs.tank.dataset.objset-0x10b.nwritten: 456\n",
            ))
            .is_err()
        );

        assert!(
            parse_dataset_stats(concat!(
                "kstat.zfs.tank.dataset.objset-0x10b.dataset_name: tank/home\n",
                "kstat.zfs.tank.dataset.objset-0x10b.nread: 123\n",
                "kstat.zfs.tank.dataset.objset-0x10b.nread: 124\n",
                "kstat.zfs.tank.dataset.objset-0x10b.nwritten: 456\n",
            ))
            .is_err()
        );
        assert!(
            parse_dataset_stats(concat!(
                "kstat.zfs.tank.dataset.objset-0x10b.dataset_name: tank/home\n",
                "kstat.zfs.tank.dataset.objset-0x10b.nread: not-a-number\n",
                "kstat.zfs.tank.dataset.objset-0x10b.nwritten: 456\n",
            ))
            .is_err()
        );
    }

    #[test]
    fn rejects_non_numeric_counters_and_tab_in_dataset_name() {
        assert!(
            parse_dataset_stats("kstat.zfs.tank.dataset.objset-0x10b.nread: not-a-number\n")
                .is_err()
        );
        assert!(
            parse_dataset_stats("kstat.zfs.tank.dataset.objset-0x10b.dataset_name: tank\towned\n")
                .is_err()
        );
    }
}
