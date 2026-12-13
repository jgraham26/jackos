./configure \
  --prefix=/usr \
  --cpu=x86_64 \
  --cross-prefix=x86_64-jackos- \
  --config-musl \
  --sysroot=../root \
  --elfinterp=/lib/ld-musl-x86_64.so.1


make -j$(nproc)