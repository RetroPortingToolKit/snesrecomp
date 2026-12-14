// The oracle describes the bus as four literal windows and constructs the
// physical ROM by duplicating the last populated block into the vacant banks.
use snesrecomp_analyzer::rom::{
    detect_rom_mapping, is_rom_address, rom_offset, vector_table_offset, RomMapping,
};

extern "C" {
    fn detects_plain(image: *const u8, size: usize) -> i32;
    fn verify_header(file: *const u8, size: i32, prefix: i32, expected_ram: u32) -> i32;
    fn finish_loaded_cart();
    fn begin_rom_geometry(size: u32, lj3m: i32);
    fn runtime_offset(bank: u8, address: u16) -> i32;
    fn verify_sram(size: u32, lj3m: i32);
}

const BANK: usize = 65536;

fn compare_header(image: &[u8], expected: bool) {
    let rust = matches!(detect_rom_mapping(image), RomMapping::ExHiRom(_));
    let c = unsafe { detects_plain(image.as_ptr(), image.len()) != 0 };
    if rust != expected || c != expected {
        panic!(
            "header of length {:#x}, extended slot {:?}: C {c} Rust {rust} expected {expected}",
            image.len(),
            image.get(0x40ffd5..0x40fffe)
        );
    }
}

fn verify_header_predicates() {
    let mut image = vec![0; 0x800001];
    image[0x40fffd] = 0x80;
    for mode in 0..=u8::MAX {
        for chip in 0..=u8::MAX {
            image[0x40ffd5] = mode;
            image[0x40ffd6] = chip;
            compare_header(&image[..0x600000], matches!(mode, 0x25 | 0x35) && chip <= 2);
        }
    }
    for mode in [0x25, 0x35] {
        for chip in 0..=2 {
            image[0x40ffd5] = mode;
            image[0x40ffd6] = chip;
            for reset in 0..=u16::MAX {
                image[0x40fffc..0x40fffe].copy_from_slice(&reset.to_le_bytes());
                compare_header(&image[..0x600000], (0x8000..0xffff).contains(&reset));
            }
        }
    }
    image[0x40fffc..0x40fffe].copy_from_slice(&0x9234u16.to_le_bytes());
    for length in 0..=image.len() {
        compare_header(&image[..length], (0x410000..=0x800000).contains(&length));
    }
    println!("header predicates matched for all 65,536 mode/type pairs, 393,216 reset cases and 8,388,610 lengths");
}

fn verify_headers() {
    for chip in 0..=2 {
        for mode in [0x25, 0x35] {
            for prefix in [0, 512] {
                for ram_exp in 0..=8 {
                    let size = 0x600000;
                    let mut file = vec![0; prefix + size];
                    let image = &mut file[prefix..];
                    image[0xffd5] = 0x31;
                    image[0xfffd] = 0x81;
                    image[0x40ffd5] = mode;
                    image[0x40ffd6] = chip;
                    image[0x40ffd8] = ram_exp;
                    image[0x40fffc..0x40fffe].copy_from_slice(&0x9234u16.to_le_bytes());
                    let ram_size = if chip == 0 || ram_exp == 0 {
                        0
                    } else {
                        1024 << ram_exp
                    };
                    assert_eq!(detect_rom_mapping(image), RomMapping::ExHiRom(size));
                    assert_eq!(vector_table_offset(image), 0x40ffe0);
                    // The C loader accepts the original file, including its copier prefix.
                    assert_eq!(
                        unsafe {
                            verify_header(file.as_ptr(), size as i32, prefix as i32, ram_size)
                        },
                        1,
                        "header mode {mode:#x} chip {chip} copier {prefix} RAM exponent {ram_exp}"
                    );
                }
            }
        }
    }
    unsafe { finish_loaded_cart() }
    println!("108 header cases: modes 25/35, 3 cart types, 2 prefixes, 9 SRAM declarations");
}

fn verify_geometry(banks: usize, board: i32) {
    let size = banks * BANK;
    let mapping = RomMapping::ExHiRom(size);
    unsafe { begin_rom_geometry(size as u32, board) };
    let mut physical: Vec<usize> = (0..banks).collect();
    while physical.len() < 128 {
        let n = physical.len();
        let last_block = 1 << n.trailing_zeros();
        physical.extend_from_within(n - last_block..n);
    }
    for bank in 0..256 {
        let (first, file_bank): (usize, usize) = match bank {
            0x00..=0x3f => (0x8000, 64 + bank),
            0x40..=0x7d => (0, bank),
            0x7e..=0x7f => (BANK, 0),
            0x80..=0xbf => (0x8000, bank - 0x80),
            _ => (0, bank - 0xc0),
        };
        let base = physical[file_bank] * BANK;
        for addr in 0..BANK {
            let expected = if addr >= first {
                (base + addr) as i32
            } else {
                -1
            };
            let runtime = unsafe { runtime_offset(bank as u8, addr as u16) };
            let analyzer = if is_rom_address(mapping, bank as u32, addr as u32) {
                rom_offset(mapping, bank as u32, addr as u32) as i32
            } else {
                -1
            };
            if runtime != expected || analyzer != expected {
                panic!("size {size:#x} board {board} ${bank:02x}:{addr:04x}: expected {expected:#x}, C {runtime:#x}, Rust {analyzer:#x}");
            }
        }
    }
}

// For partial banks, build the sequence of copy operations that would fill
// the cartridge image, then walk it backwards to find the original byte.
// This is the byte-granular counterpart to copying bank IDs in verify_geometry.
fn verify_partial_tails(board: i32) {
    let mut copies = Vec::with_capacity(23);
    let mut sizes = 0;
    let mut probes = 0;
    for size in 0x410001usize..0x800000 {
        if size % BANK == 0 {
            continue;
        }
        sizes += 1;
        copies.clear();
        let mut length = size;
        while length < 0x800000 {
            let block = 1 << length.trailing_zeros();
            copies.push((length, block));
            length += block;
        }
        unsafe { begin_rom_geometry(size as u32, board) };
        let mapping = RomMapping::ExHiRom(size);
        for logical in [
            size - 1,
            size,
            size + 1,
            0x7dffff,
            0x7fffff,
            0x7fffff - (size - 0x400000),
        ] {
            if logical >= 0x800000 {
                continue;
            }
            let mut bank = logical / BANK;
            let addr = logical % BANK;
            if bank >= 0x7e {
                if addr < 0x8000 {
                    continue; // no cartridge window here
                }
                bank -= 0x40; // upper-half window under the WRAM banks
            }
            let mut expected = logical;
            for &(start, block) in copies.iter().rev() {
                if expected >= start {
                    expected -= block;
                }
            }
            let runtime = unsafe { runtime_offset(bank as u8, addr as u16) };
            let analyzer = rom_offset(mapping, bank as u32, addr as u32);
            assert!(runtime == expected as i32 && analyzer == expected,
                    "partial size {size:#x} board {board} logical {logical:#x}: C {runtime:#x} Rust {analyzer:#x} expected {expected:#x}");
            probes += 1;
        }
    }
    println!(
        "board {board}: {probes} byte-offset probes matched across all {sizes} partial-bank sizes"
    );
}

fn main() {
    verify_header_predicates();
    verify_headers();
    for board in [0, 1] {
        verify_partial_tails(board);
        for banks in 65..=128 {
            verify_geometry(banks, board);
        }
        for ram_size in [0, 2048, 4096, 8192, 16384, 32768, 65536, 131072, 262144] {
            unsafe { verify_sram(ram_size, board) };
        }
        println!("board {board}: 1,073,741,824 ROM address cases and 150,994,944 SRAM decode/read/write cases matched");
    }
}
