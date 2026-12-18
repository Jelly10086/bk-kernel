from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

BUILD = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(BUILD))
from zsmalloc import ABI, check_builtin


class AllocatorTests(unittest.TestCase):
    def test_chain_selection_from_kernel_source(self):
        text = (BUILD.parent / 'mm/zsmalloc.c').read_text()
        function = re.search(r'static int calculate_zspage_chain_size\(.*?\n\}', text, re.S).group()
        main = r'''
#include <assert.h>
#include <limits.h>
#define PAGE_SIZE 4096
#define ZS_MAX_PAGES_PER_ZSPAGE 8
#define is_power_of_2(x) ((x) && !((x) & ((x) - 1)))
FUNCTION
int main(void) {
    assert(calculate_zspage_chain_size(208) == 3);
    for (int size = 32; size <= PAGE_SIZE; size += 16) {
        int selected = calculate_zspage_chain_size(size);
        assert(selected >= 1 && selected <= 8);
        if (is_power_of_2(size)) assert(selected == 1);
        for (int pages = 1; pages <= 8; pages++)
            assert((selected * PAGE_SIZE) % size <= (pages * PAGE_SIZE) % size);
    }
    return 0;
}
'''.replace('FUNCTION', function)
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / 'test.c').write_text(main)
            subprocess.run(['gcc', '-Wall', '-Wextra', '-Werror', str(root / 'test.c'),
                            '-o', str(root / 'test')], check=True)
            subprocess.run([str(root / 'test')], check=True)


class BuiltinTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.out = Path(temp.name)
        self.config = {'CONFIG_ZRAM=y', 'CONFIG_ZSMALLOC=y', 'CONFIG_ZSMALLOC_CHAIN_SIZE=8',
                       'CONFIG_ZRAM_WRITEBACK=y', 'CONFIG_ZRAM_SHENG=y', 'CONFIG_MODVERSIONS=y',
                       'CONFIG_ZRAM_MULTI_COMP=y', 'CONFIG_ZRAM_BACKEND_LZ4HC=y',
                       'CONFIG_ZRAM_COMPRESSED_WRITEBACK_DEFAULT=y',
                       'CONFIG_ZRAM_DEF_RECOMP="zstd"',
                       'CONFIG_ZRAM_AUTO_RECOMPRESS=y'}
        self.info = self.out / 'modules.builtin.modinfo'
        self.info.write_bytes(b'zram.version=bkk-zram1\0zsmalloc.version=bkk-zs1\0')
        self.symbols = self.out / 'Module.symvers'
        self.symbols.write_text(''.join(f'{crc}\t{name}\tvmlinux\tEXPORT_SYMBOL_GPL\n'
                                        for name, crc in ABI.items()))

    def test_pair_is_linked_into_vmlinux(self):
        check_builtin(self.out, self.config)
        self.symbols.write_text(self.symbols.read_text().replace('vmlinux', 'mm/zsmalloc', 1))
        with self.assertRaisesRegex(ValueError, 'KMI'):
            check_builtin(self.out, self.config)

    def test_modular_or_incomplete_configuration_is_rejected(self):
        for option in ('CONFIG_ZRAM', 'CONFIG_ZSMALLOC', 'CONFIG_ZRAM_SHENG', 'CONFIG_ZRAM_WRITEBACK'):
            with self.subTest(option=option), self.assertRaisesRegex(ValueError, option):
                check_builtin(self.out, self.config.difference({option + '=y'}) | {option + '=m'})

    def test_unmatched_driver_is_rejected(self):
        self.info.write_bytes(b'zsmalloc.version=bkk-zs1\0')
        with self.assertRaisesRegex(ValueError, 'CaT'):
            check_builtin(self.out, self.config)


if __name__ == '__main__':
    unittest.main()
