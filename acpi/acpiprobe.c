/*
 * acpiprobe - read-only ACPI table probe for OpenServer 5.0.7.
 *
 * OpenServer has no ACPI support, but a VMware or QEMU guest is presented with
 * ACPI hardware regardless, and an ACPI power off is a single word written to
 * the PM1a control register. This program finds the values that write needs. It
 * only reads /dev/mem and changes nothing.
 *
 * What it reports:
 *   PM1a_CNT_BLK / PM1b_CNT_BLK  the port(s) to write
 *   SLP_TYPa / SLP_TYPb          the S5 sleep type, from the DSDT's \_S5_ object
 *   SMI_CMD / ACPI_ENABLE        whether ACPI mode must be enabled first
 *
 * Build: gcc -O2 -Wall acpiprobe.c -o acpiprobe
 * Run as root.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

static int memfd = -1;

/* Read len bytes of physical memory at pa. Returns 0 on success. */
static int pread_phys(unsigned long pa, void *buf, size_t len) {
    if (lseek(memfd, (long)pa, SEEK_SET) == (long)-1) return -1;
    {
        size_t got = 0;
        while (got < len) {
            int n = read(memfd, (char *)buf + got, len - got);
            if (n <= 0) return -1;
            got += n;
        }
    }
    return 0;
}

static unsigned long rd32(const unsigned char *p) {
    return (unsigned long)p[0] | ((unsigned long)p[1] << 8) |
           ((unsigned long)p[2] << 16) | ((unsigned long)p[3] << 24);
}
static unsigned int rd16(const unsigned char *p) {
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8);
}

/* Sum of len bytes, for an ACPI checksum (valid tables sum to 0 mod 256). */
static int csum(const unsigned char *p, size_t len) {
    unsigned char s = 0; size_t i;
    for (i = 0; i < len; i++) s = (unsigned char)(s + p[i]);
    return s;
}

/* Scan a physical range for "RSD PTR ", which is 16-byte aligned. */
static unsigned long find_rsdp(unsigned long start, unsigned long end) {
    unsigned char buf[16];
    unsigned long pa;
    for (pa = start; pa < end; pa += 16) {
        if (pread_phys(pa, buf, 16) != 0) continue;
        if (memcmp(buf, "RSD PTR ", 8) == 0) {
            unsigned char full[20];
            if (pread_phys(pa, full, 20) != 0) continue;
            if (csum(full, 20) != 0) {
                printf("  (RSD PTR at 0x%05lx has a bad checksum, skipping)\n", pa);
                continue;
            }
            return pa;
        }
    }
    return 0;
}

int main(void) {
    unsigned char rsdp[36], hdr[36];
    unsigned long rsdp_pa, rsdt_pa, fadt_pa = 0, dsdt_pa;
    unsigned long rsdt_len, n, i;
    unsigned char *fadt, *dsdt;

    memfd = open("/dev/mem", O_RDONLY);
    if (memfd < 0) { fprintf(stderr, "open /dev/mem: %s\n", strerror(errno)); return 1; }

    printf("== looking for the RSDP ==\n");
    /* The EBDA first, then the BIOS area. */
    {
        unsigned char seg[2];
        unsigned long ebda = 0;
        if (pread_phys(0x40EUL, seg, 2) == 0) {
            ebda = (unsigned long)rd16(seg) << 4;
            if (ebda >= 0x80000UL && ebda < 0xA0000UL) {
                printf("  EBDA at 0x%05lx\n", ebda);
                rsdp_pa = find_rsdp(ebda, ebda + 1024);
                if (rsdp_pa) goto found;
            }
        }
    }
    rsdp_pa = find_rsdp(0xE0000UL, 0x100000UL);
found:
    if (!rsdp_pa) {
        printf("  NOT FOUND. No ACPI tables are exposed to this guest.\n");
        close(memfd); return 2;
    }
    if (pread_phys(rsdp_pa, rsdp, 36) != 0) { perror("read rsdp"); return 1; }
    printf("  RSDP at 0x%05lx, revision %u, OEM '%.6s'\n",
           rsdp_pa, (unsigned)rsdp[15], (char *)rsdp + 9);

    rsdt_pa = rd32(rsdp + 16);
    printf("  RSDT at 0x%08lx\n", rsdt_pa);
    if (pread_phys(rsdt_pa, hdr, 36) != 0) { perror("read rsdt"); return 1; }
    if (memcmp(hdr, "RSDT", 4) != 0) {
        printf("  that is not an RSDT (signature '%.4s')\n", (char *)hdr);
        close(memfd); return 3;
    }
    rsdt_len = rd32(hdr + 4);
    n = (rsdt_len - 36) / 4;
    printf("  RSDT length %lu, %lu table pointers\n", rsdt_len, n);

    printf("\n== tables ==\n");
    for (i = 0; i < n && i < 64; i++) {
        unsigned char ent[4], th[36];
        unsigned long tpa;
        if (pread_phys(rsdt_pa + 36 + i * 4, ent, 4) != 0) continue;
        tpa = rd32(ent);
        if (pread_phys(tpa, th, 36) != 0) continue;
        printf("  %.4s at 0x%08lx, length %lu\n", (char *)th, tpa, rd32(th + 4));
        if (memcmp(th, "FACP", 4) == 0) fadt_pa = tpa;
    }
    if (!fadt_pa) { printf("\n  No FACP (FADT) table. Stopping.\n"); close(memfd); return 4; }

    printf("\n== FADT at 0x%08lx ==\n", fadt_pa);
    {
        unsigned long flen;
        if (pread_phys(fadt_pa, hdr, 36) != 0) { perror("read fadt"); return 1; }
        flen = rd32(hdr + 4);
        if (flen < 0x5C) flen = 0x5C;
        fadt = (unsigned char *)malloc(flen);
        if (!fadt || pread_phys(fadt_pa, fadt, flen) != 0) { perror("read fadt body"); return 1; }

        printf("  SMI_CMD       0x%08lx\n", rd32(fadt + 0x30));
        printf("  ACPI_ENABLE   0x%02x   ACPI_DISABLE 0x%02x\n",
               fadt[0x34], fadt[0x35]);
        printf("  SCI_INT       %u\n", rd16(fadt + 0x2E));
        printf("  PM1a_EVT_BLK  0x%08lx\n", rd32(fadt + 0x38));
        printf("  PM1b_EVT_BLK  0x%08lx\n", rd32(fadt + 0x3C));
        printf("  **PM1a_CNT_BLK  0x%08lx**\n", rd32(fadt + 0x40));
        printf("  PM1b_CNT_BLK  0x%08lx\n", rd32(fadt + 0x44));
        printf("  PM1_CNT_LEN   %u\n", fadt[0x59]);
        dsdt_pa = rd32(fadt + 0x28);
        printf("  DSDT          0x%08lx\n", dsdt_pa);
    }

    printf("\n== the \\_S5_ object in the DSDT ==\n");
    {
        unsigned long dlen;
        if (pread_phys(dsdt_pa, hdr, 36) != 0) { perror("read dsdt"); return 1; }
        if (memcmp(hdr, "DSDT", 4) != 0) {
            printf("  not a DSDT (signature '%.4s')\n", (char *)hdr);
            close(memfd); return 5;
        }
        dlen = rd32(hdr + 4);
        printf("  DSDT length %lu\n", dlen);
        dsdt = (unsigned char *)malloc(dlen);
        if (!dsdt || pread_phys(dsdt_pa, dsdt, dlen) != 0) { perror("read dsdt body"); return 1; }

        for (i = 0; i + 4 < dlen; i++) {
            if (memcmp(dsdt + i, "_S5_", 4) == 0) {
                unsigned long j, show = (i + 20 < dlen) ? 20 : dlen - i;
                printf("  found '_S5_' at DSDT offset %lu\n", i);
                printf("  raw AML:");
                for (j = 0; j < show; j++) printf(" %02x", dsdt[i + j]);
                printf("\n");
                /* NameOp '_S5_' PackageOp pkglen numelem <elements>.
                 * Walk to the package contents and pull the first two integers,
                 * which are SLP_TYPa and SLP_TYPb. */
                {
                    unsigned long k = i + 4;
                    int vals[2]; int got = 0;
                    if (k < dlen && dsdt[k] == 0x12) {    /* PackageOp */
                        k++;
                        /* PkgLength: top two bits of the lead byte give the
                         * number of following bytes. */
                        k += 1 + ((dsdt[k] >> 6) & 3);
                        k++;                               /* NumElements */
                        while (k < dlen && got < 2) {
                            if (dsdt[k] == 0x0A) { vals[got++] = dsdt[k+1]; k += 2; }
                            else if (dsdt[k] == 0x00) { vals[got++] = 0; k++; }
                            else if (dsdt[k] == 0x01) { vals[got++] = 1; k++; }
                            else if (dsdt[k] == 0x0B) { vals[got++] = rd16(dsdt+k+1); k += 3; }
                            else break;
                        }
                    }
                    if (got >= 1) {
                        printf("  **SLP_TYPa = %d**", vals[0]);
                        if (got >= 2) printf("   SLP_TYPb = %d", vals[1]);
                        printf("\n");
                        printf("\n  To power off: outw(0x%04x, PM1a_CNT)   "
                               "(SLP_TYPa << 10) | SLP_EN(0x2000)\n",
                               (vals[0] << 10) | 0x2000);
                    } else {
                        printf("  could not parse the package; read the raw AML above\n");
                    }
                }
                break;
            }
        }
        if (i + 4 >= dlen) printf("  '_S5_' not found in the DSDT\n");
    }

    close(memfd);
    return 0;
}
