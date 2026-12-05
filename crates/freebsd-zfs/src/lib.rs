//! Shell-free FreeBSD ZFS telemetry used by the legacy btop UI.
#![deny(unsafe_op_in_unsafe_fn)]
#![deny(unused_must_use)]

use std::fmt::Write as _;
use std::io::Read;
use std::process::{Command, Stdio};
use std::thread;

const MAX_COMMAND_OUTPUT: usize = 256 * 1024;
const MAX_POOL_INPUT: usize = 16 * 1024;
const MAX_SANITIZE_INPUT: usize = 64 * 1024;
const MAX_FFI_OUTPUT: usize = 1024 * 1024;
const MAX_WORKERS: usize = 8;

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
            .all(|byte| byte.is_ascii_alphanumeric() || matches!(byte, b'_' | b'-' | b'.' | b'%'))
}

fn encode_pool_name(name: &str) -> Option<String> {
    if !valid_pool_name(name) {
        return None;
    }
    Some(name.replace('.', "%25"))
}

fn run_bounded(program: &str, args: &[&str]) -> Result<Vec<u8>, ()> {
    let mut child = Command::new(program)
        .args(args)
        .env_clear()
        .env("LC_ALL", "C")
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .spawn()
        .map_err(|_| ())?;

    let Some(mut stdout) = child.stdout.take() else {
        let _ = child.kill();
        let _ = child.wait();
        return Err(());
    };
    let mut output = Vec::with_capacity(4096);
    let read_result = (&mut stdout)
        .take((MAX_COMMAND_OUTPUT + 1) as u64)
        .read_to_end(&mut output);
    drop(stdout);

    if read_result.is_err() || output.len() > MAX_COMMAND_OUTPUT {
        let _ = child.kill();
        let _ = child.wait();
        return Err(());
    }

    let status = child.wait().map_err(|_| ())?;
    if !status.success() {
        return Err(());
    }
    Ok(output)
}

fn list_pools() -> Result<Vec<u8>, ()> {
    let output = run_bounded("/sbin/zpool", &["list", "-H", "-o", "name"])?;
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
    let mut datasets = Vec::new();
    let mut current = DatasetStats::default();

    for line in output.lines() {
        let Some((_, fields)) = line.split_once(": ") else {
            continue;
        };
        let Some((key, value)) = fields.split_once(": ") else {
            continue;
        };
        let value = value.trim();

        match key.trim() {
            "nread" => current.read = value.parse().map_err(|_| ())?,
            "nwritten" => current.written = value.parse().map_err(|_| ())?,
            "dataset_name" => {
                if !valid_dataset_name(value) {
                    return Err(());
                }
                current.name.clear();
                current.name.push_str(value);
                datasets.push(std::mem::take(&mut current));
            }
            _ => {}
        }
    }

    Ok(datasets)
}

fn collect_pool(pool: &str) -> Result<Vec<DatasetStats>, ()> {
    if !valid_pool_name(pool) {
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

fn sanitize_terminal_text(input: &[u8], replacement: u8) -> Vec<u8> {
    let decoded = String::from_utf8_lossy(input);
    let replacement = if (0x20..=0x7E).contains(&replacement) {
        char::from(replacement)
    } else {
        ' '
    };
    let mut output = String::with_capacity(decoded.len());
    let mut state = TerminalState::Ground;

    for character in decoded.chars() {
        state = match state {
            TerminalState::Ground => match character {
                '\u{001B}' => TerminalState::Escape,
                '\u{009B}' => TerminalState::Csi,
                '\u{0090}' | '\u{0098}' | '\u{009D}' | '\u{009E}' | '\u{009F}' => {
                    TerminalState::StringSequence
                }
                '\u{009C}' => TerminalState::Ground,
                value if is_bidi_control(value) => TerminalState::Ground,
                value if value.is_control() => {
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

    output.into_bytes()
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

fn sanitize_terminal_text(input: &[u8], replacement: u8) -> Vec<u8> {
    let decoded = String::from_utf8_lossy(input);
    let replacement = if (0x20..=0x7E).contains(&replacement) {
        char::from(replacement)
    } else {
        ' '
    };
    let mut output = String::with_capacity(decoded.len());
    let mut state = TerminalState::Ground;

    for character in decoded.chars() {
        state = match state {
            TerminalState::Ground => match character {
                '\u{001B}' => TerminalState::Escape,
                '\u{009B}' => TerminalState::Csi,
                '\u{0090}' | '\u{0098}' | '\u{009D}' | '\u{009E}' | '\u{009F}' => {
                    TerminalState::StringSequence
                }
                '\u{009C}' => TerminalState::Ground,
                value if is_bidi_control(value) => TerminalState::Ground,
                value if value.is_control() => {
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
/// a writable region of at least capacity bytes.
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
/// point to a writable region of at least `capacity` bytes.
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
        DatasetStats, encode_pool_name, parse_dataset_stats, sanitize_terminal_text,
        valid_pool_name,
    };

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
        assert_eq!(String::from_utf8(output).unwrap(), "a\u{FFFD} ");
    }

    #[test]
    fn encodes_pool_separator_without_accepting_shell_syntax() {
        assert_eq!(
            encode_pool_name("tank.archive"),
            Some("tank%25archive".to_owned())
        );
        assert!(encode_pool_name("tank;id").is_none());
        assert!(encode_pool_name("tank/child").is_none());
        assert!(!valid_pool_name(""));
    }

    #[test]
    fn parses_multiple_dataset_records() {
        let input = concat!(
            "kstat.zfs.tank.dataset: nread: 123\n",
            "kstat.zfs.tank.dataset: nwritten: 456\n",
            "kstat.zfs.tank.dataset: dataset_name: tank/home\n",
            "kstat.zfs.tank.dataset: nread: 7\n",
            "kstat.zfs.tank.dataset: nwritten: 9\n",
            "kstat.zfs.tank.dataset: dataset_name: tank/var\n",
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
    fn rejects_non_numeric_counters_and_tab_in_dataset_name() {
        assert!(parse_dataset_stats("kstat: nread: not-a-number\n").is_err());
        assert!(parse_dataset_stats("kstat: dataset_name: tank\towned\n").is_err());
    }
}
