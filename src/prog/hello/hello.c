#include <stdio.h>

int main() {
    FILE* f = fopen("/seek.bin", "wb");
    fwrite("AAAA", 1, 4, f);
    fseek(f, 4096, SEEK_SET);
    fwrite("BBBB", 1, 4, f);
    fseek(f, 0, SEEK_SET);
    fwrite("ZZZZ", 1, 4, f);
    fclose(f);
    return 0;
}