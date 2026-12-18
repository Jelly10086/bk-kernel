from pathlib import Path


ABI = {
    'zs_unmap_object': '0x924c46f8', 'zs_create_pool': '0xbcf1f0e6',
    'zs_free': '0x958df3ac', 'zs_pool_stats': '0x7cceaf92',
    'zs_destroy_pool': '0xc69b7ee5', 'zs_get_total_pages': '0xcbe56bc2',
    'zs_compact': '0x5da67adc', 'zs_malloc': '0xb29533ee',
    'zs_map_object': '0xc341ae6d', 'zs_huge_class_size': '0x3d8baf3b',
}


def check_builtin(out: Path, config: set[str]) -> None:
    required = {'CONFIG_ZSMALLOC=y', 'CONFIG_ZSMALLOC_CHAIN_SIZE=8', 'CONFIG_ZRAM=y',
                'CONFIG_ZRAM_WRITEBACK=y', 'CONFIG_ZRAM_SHENG=y', 'CONFIG_MODVERSIONS=y',
                'CONFIG_ZRAM_MULTI_COMP=y', 'CONFIG_ZRAM_BACKEND_LZ4HC=y',
                'CONFIG_ZRAM_COMPRESSED_WRITEBACK_DEFAULT=y',
                'CONFIG_ZRAM_DEF_RECOMP="zstd"',
                'CONFIG_ZRAM_AUTO_RECOMPRESS=y'}
    if required - config:
        raise ValueError(f'缺少配置：{sorted(required - config)}')
    versions = set((out / 'modules.builtin.modinfo').read_bytes().split(b'\0'))
    if not {b'zsmalloc.version=bkk-zs1', b'zram.version=bkk-zram1'} <= versions:
        raise ValueError('内核未内建配套的 CaT zsmalloc 和 zram')
    exports = {}
    for line in (out / 'Module.symvers').read_text().splitlines():
        crc, name, provider, *_ = line.split()
        if name in ABI:
            exports[name] = (crc.lower(), provider)
    if any(exports.get(name) != (crc, 'vmlinux') for name, crc in ABI.items()):
        raise ValueError('内建 zsmalloc 导出接口与 sheng 原厂 KMI 不一致')
