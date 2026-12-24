from pathlib import Path
p = Path('beam_data.c')
raw = p.read_bytes()
start = raw.index(b'\nvoid my_copy(')
end = raw.index(b'\n}', start)+2
# 仅替换 x86 测试副本的 ARM 汇编搬运；保留 64B 对齐及零长度也搬运 64B 的旧行为。
Path('beam_data_host.c').write_bytes(raw[:start] + b'''
void my_copy(volatile unsigned char *dst, volatile unsigned char *src, int sz)
{
    int count = (sz + 63) & ~63;
    if (!count) count = 64;
    while (count--) *dst++ = *src++;
}''' + raw[end:])
