#!/usr/bin/env python3
"""Build the `pipa_k` DSDT for Xiaomi Pad 6 (pipa) from Silicium-ACPI's pipa DSDT.

Silicium-ACPI's Platforms/Xiaomi/pipa/DSDT.aml is Qualcomm's SM8250 MTP DSDT with pipa
edits, but every HID was renamed QCOM25xx -> QCOM05xx, so no WOA-Project Kona BSP driver
(windows_silicon_qcom_kona) can bind. This script:
  1. renames QCOM05 -> QCOM25 (same length, in-place, 152 occurrences)
  2. changes the TLMM GPIO controller (GIO0) _UID from 0 to 1, so an existing Windows
     install re-detects it and installs qcgpio instead of the inbox genpass driver
  3. (--ufs-rails) points the UFS0 PEP power votes at pipa's real UFS rails: the MTP DSDT
     votes LDO10_A (VCC, 2.904 V) and LDO3_C (VCCQ, 1.2 V), but pipa's UFS uses
     PM8150 L17A (VCC) and L6A (VCCQ) according to the stock device tree. Only the UFS0
     PEP entries are changed (occurrence indices verified against the Silicium-ACPI
     8c4cdc43 pipa DSDT).
  4. fixes the ACPI table checksum

  (--ufs-dep-scm) UFS0's _DEP on \\_SB.PEP0 -> \\_SB.SCM0 (boot-start qcscm), so the boot disk does not
     wait for PEP0. With qcpep installed but failing (code 31), Windows still boots.
  (--ufs-nopep) EXPERIMENT: renames the three PEP config entries for "\\_SB.UFS0" to "\\_SB.UFSZ"
     so PEP does not power-manage the UFS controller (it stays as UEFI left it).

  (--pkg-fix) Silicium removed PM8009 entries from 8 packages but kept their element counts
     (PEP0 PPPP 61->57, PRRP 33->27, 6 camera CPXC packages). qcpep fails parsing PPRR with
     STATUS_ACPI_INVALID_DATA (0xC014000F). Fixes the NumElements bytes.

  (--pcie-nopep) renames the three PEP config entries for "\\_SB.PCI0" to "\\_SB.PCIZ"
     so PEP does not power-manage PCIe0 (keeps UEFI-configured root complex / ECAM alive).

  (--pipa-gpu) Fixes SC8180X/SM8150 physical bases in \\_SB.GPU0._CRS (ABUF/BBUF: KGSL 3D0
     0x02C00000->0x03D00000, GMU 0x02C60000->0x03D60000, GPU_CC 0x02C90000->0x03D90000,
     ABUF PDC 0x0B280000->0x0B290000 & 0x0B480000->0x0B490000) and repoints PEP0 GPU0
     DISPLAY (Component 0) FSTATE 1 TLMMGPIO pin 0x08 -> 0x42 (pipa gpio66 sde_te/mdp_vsync)
     to protect Touch SPI (GPIO 8-11).

  (--pipa-battery) Updates PMBT/BFCC battery design specs for pipa (8840 mAh / 34300 mWh,
     3400..4370 mV, single-cell PM8150B Li-Ion), unparks/repurposes I2C8 as i2c16 (QUP2 SE2
     @0x888000, GSIV 0x268, wrap2_s2, QUP_2, gpio48/49), and appends \\_SB.CHG0 (PIPA2597
     bq2597x/sc8551 @0x66, 400 kHz, IRQ TLMM gpio68).

  (--pipa-typec) Updates UCP0/CON0 (source 5V/3A, sink 5V/3A + 5-9V/5A, DP Alt-Mode SVID 0xFF01
     VDO 0x00001C46), PTCC LDO2_A (3.1 V), CFSA (FSA04480 @0x42 on I2C5, 400 kHz, _STA=0x0F),
     adds \\_SB.IC17 (i2c17 QUP2 SE3 @0x88C000, GSIV 0x269, wrap2_s3, QUP_2, gpio52/53 in PEP0)
     freeing GSIV 0x269 from parked UR18, and appends \\_SB.REDR (PIPA5169 PS5169 @0x28, 400 kHz).

  (--pipa-audio) Exposes \\_SB.I2C1 (QUP0 SE1 @0x00984000, _UID 1, GSIV 0x27A, wrap0_s1,
     QUP_0, gpio4/5) and \\_SB.I2C3 (QUP0 SE3 @0x0098C000, _UID 3, GSIV 0x27C, wrap0_s3, QUP_0,
     gpio119/120; GSIV 0x27C and wrap0_s3 are freed by --pipa-spi4), clears the legacy
     \\_SB.SPI4 claim in \\_SB.ADSP.SLM1.ADCM.AUDD._CRS, and appends the 4 AW88261 smart amp
     nodes (\\_SB.AMP0..AMP3, _HID PIPA8826, _UID 0..3). ADSP reserved memory verification:
     pipa DTS adsp_mem (0x8BB00000, 0x2500000) fits inside UEFI MemoryMapLib "PIL Reserved"
     (0x86200000..0x92700000); note squashed pipa qcadsp8250.mbn ELF loads at 0x89500000..
     0x8BA00000 (0x2500000, also inside PIL Reserved), whereas Kona qcsubsys_ext_adsp8250.inf
     defaults MemoryReservation to 0x1A00000 and qcpil8250.inf PGCM overlaps DXE Heap.

  (--pipa-touch-irq) Appends TLMM GPIO 39 GpioInt (Edge, ActiveHigh, Exclusive, PullDefault)
     to \\_SB.SPI4._CRS for interrupt-driven Novatek NT36532 touch and adds \\_SB.GIO0 to
     \\_SB.SPI4._DEP so qcgpio8250 starts before nt36532spi binds GPIO 39.

  (--pipa-hall) Appends \\_SB.HALL (ACPI\\PIPA0C0D, _UID 0, _DEP { \\_SB.GIO0 }, _STA 0x0F)
     with TLMM GPIO 110 GpioInt (Edge, ActiveBoth, ExclusiveAndWake, PullUp, 15ms debounce)
     and GpioIo (InputOnly, PullUp, 15ms debounce) for the magnetic Hall cover sensor / Lid.

  (--pipa-cdsp) Adds Alias (\\_SB.PSUB, _SUB) to \\_SB.PILC (ACPI\\QCOM251B) so PIL/CDSP/ADSP
     subsystem extension INFs matching SUBSYS_MTP08250 bind cleanly.

  (--pipa-nfc) Opt-in: appends \\_SB.NFC0 (ACPI\\NXP10001, _CID PIPA0NFC, _UID 0, _DEP { \\_SB.I2C1 },
     I2C 0x28 @400kHz on \\_SB.I2C1, requires --pipa-audio). Does not claim GPIO 110 (owned by HALL).

  (--pipa-camera) Opt-in: verifies Spectra 380 camera nodes (CAMP/MPCS/VFE0/CAMS/CAMF/CAMI)
     _DEP/_SUB integrity and ensures explicit _STA=0x0F on \\_SB.MPCS (QCOM25A4) and \\_SB.VFE0 (QCOM2528).

Usage: make_pipa_k.py <Silicium-ACPI>/Platforms/Xiaomi/pipa/DSDT.aml <out>/DSDT.aml [--keep-uid] [--ufs-rails] [--ufs-nopep] [--ufs-dep-scm] [--pkg-fix] [--qpep-crs] [--pipa-qup] [--pipa-i2c15] [--pipa-bklt] [--pipa-spi4] [--pipa-touch-irq] [--pipa-hall] [--pipa-cdsp] [--pipa-nfc] [--pipa-camera] [--pipa-bt] [--pipa-btpwr] [--pipa-bt-own] [--pipa-wpwr] [--pipa-pcie] [--pcie-nopep] [--pipa-gpu] [--pipa-battery] [--pipa-typec] [--pipa-audio]
"""
import sys, re, struct


def aml_dec_pkglen(b, off):
    """Decode an ACPI AML PkgLength at off -> (pkg_len, encoded_byte_count)."""
    b0 = b[off]
    nf = b0 >> 6
    if nf == 0:
        return (b0 & 0x3F), 1
    val = b0 & 0x0F
    for k in range(nf):
        val |= b[off + 1 + k] << (4 + 8 * k)
    return val, 1 + nf


def aml_enc_pkglen_fixed(plen, nb):
    """Encode pkg_len using an exact nb-byte AML PkgLength representation."""
    if nb == 1:
        assert 0 <= plen < 64, f'PkgLength {plen} overflows 1 byte'
        return bytes([plen])
    limits = {2: 1 << 12, 3: 1 << 20, 4: 1 << 28}
    assert nb in limits and 0 <= plen < limits[nb], f'PkgLength {plen} overflows {nb} bytes'
    nf = nb - 1
    out = bytearray([((nf & 3) << 6) | (plen & 0x0F)])
    rest = plen >> 4
    for _ in range(nf):
        out.append(rest & 0xFF)
        rest >>= 8
    return bytes(out)


def aml_enc_pkglen(body_len):
    """Encode minimal AML PkgLength whose total includes its own header length."""
    for nb, limit in ((1, 64), (2, 1 << 12), (3, 1 << 20), (4, 1 << 28)):
        if body_len + nb < limit:
            return aml_enc_pkglen_fixed(body_len + nb, nb)
    raise ValueError(f'AML body too large: {body_len}')


def aml_wrap(prefix, body):
    """Wrap AML body bytes with opcode prefix and computed PkgLength."""
    return prefix + aml_enc_pkglen(len(body)) + body


def aml_const_int(val):
    """Encode an ACPI AML integer literal."""
    if val == 0:
        return b'\x00'
    if val == 1:
        return b'\x01'
    if val <= 0xFF:
        return b'\x0a' + bytes([val])
    if val <= 0xFFFF:
        return b'\x0b' + struct.pack('<H', val)
    return b'\x0c' + struct.pack('<I', val)


def aml_resource_template(items):
    """Build an ACPI ResourceTemplate Buffer including EndTag."""
    buf = items + b'\x79\x00'
    return aml_wrap(b'\x11', aml_const_int(len(buf)) + buf)


def aml_i2c_serial_bus_v2(addr, speed_hz, ctrl_path):
    """Encode an I2cSerialBusV2 ResourceConsumer 7-bit Exclusive descriptor."""
    tail = ctrl_path + b'\x00'
    payload = (b'\x01\x00\x01\x02\x00\x00\x01\x06\x00' +
               struct.pack('<IH', speed_hz, addr) + tail)
    assert len(payload) == 15 + len(tail)
    return b'\x8e' + struct.pack('<H', len(payload)) + payload


def _aml_gpio_gio0(conn_type, int_io_flags, pin_cfg, pin, debounce=0):
    """Encode an ACPI GPIO Connection Descriptor targeting \\_SB.GIO0."""
    src = b'\\_SB.GIO0\x00'
    payload = (struct.pack('<BBHHBHH', 0x01, conn_type, 0x0001, int_io_flags, pin_cfg, 0, debounce) +
               struct.pack('<HBHHHH', 0x0017, 0, 0x0019, 0x0023, 0, pin) +
               src)
    assert len(payload) == 32, f'GPIO payload len={len(payload)}'
    return b'\x8c' + struct.pack('<H', len(payload)) + payload


def aml_gpio_int_gio0(pin, int_io_flags=0x0003, pin_cfg=0x01, debounce=0):
    """Encode GpioInt targeting \\_SB.GIO0 (default: Edge, ActiveLow, Exclusive, PullUp, debounce=0)."""
    return _aml_gpio_gio0(0x00, int_io_flags, pin_cfg, pin, debounce)


def aml_gpio_io_gio0(pin, int_io_flags=0x0002, pin_cfg=0x00, debounce=0):
    """Encode GpioIo targeting \\_SB.GIO0 (default: Exclusive, PullDefault, OutputOnly, debounce=0)."""
    return _aml_gpio_gio0(0x01, int_io_flags, pin_cfg, pin, debounce)


def aml_dsd_props(pairs):
    """Encode Name (_DSD, ...) with the standard ACPI Device Properties UUID."""
    dsd_uuid = bytes.fromhex('14d8ffdaba6e8c4d8a91bc9bbf4aa301')
    uuid_buf = aml_wrap(b'\x11', aml_const_int(len(dsd_uuid)) + dsd_uuid)
    prop_items = b''.join(
        aml_wrap(b'\x12', b'\x02\r' + k + b'\x00' + aml_const_int(v))
        for k, v in pairs
    )
    prop_pkg = aml_wrap(b'\x12', bytes([len(pairs)]) + prop_items)
    return b'\x08_DSD' + aml_wrap(b'\x12', b'\x02' + uuid_buf + prop_pkg)


def aml_qup_ctrl(name4, uid, mmio_base, gsiv):
    """Encode a QUPv3 I2C controller Device(QCOM2511) node under \\_SB."""
    crs = aml_resource_template(
        b'\x86\x09\x00\x01' + struct.pack('<II', mmio_base, 0x00004000) +
        b'\x89\x06\x00\x01\x01' + struct.pack('<I', gsiv)
    )
    body = (
        name4 +
        b'\x08_HID\rQCOM2511\x00' +
        b'\x06\\._SB_PSUB_SUB' +
        b'\x08_UID' + aml_const_int(uid) +
        b'\x08_DEP' + aml_wrap(b'\x12', b'\x01\\._SB_PEP0') +
        b'\x08_CCA\x00' +
        b'\x14\x09_STA\x00\xa4\x0a\x0f' +
        b'\x08_CRS' + crs
    )
    return aml_wrap(b'\x5b\x82', body)


def aml_qup0_bsrc_entry(dev_path, se_clk, pin0, pin1):
    """Build a PEP0.BSRC DEVICE entry for a QUP0 I2C serial engine."""
    def kv(k, v):
        return aml_wrap(b'\x12', b'\x02\r' + k + b'\x00' + v)

    def busarb(master, slave, ab, ib):
        inner = (b'\x05\x0a\x03\r' + master + b'\x00\r' + slave + b'\x00' +
                 aml_const_int(ab) + aml_const_int(ib))
        return kv(b'BUSARB', aml_wrap(b'\x12', inner))

    def tlmm(pin, st, fn, direction, pull, drv):
        inner = (b'\x06' + aml_const_int(pin) + aml_const_int(st) + aml_const_int(fn) +
                 aml_const_int(direction) + aml_const_int(pull) + aml_const_int(drv))
        return kv(b'TLMMGPIO', aml_wrap(b'\x12', inner))

    m_ahb = b'gcc_qupv3_wrap_0_m_ahb_clk'
    comp = aml_wrap(b'\x12', b'\x03\rCOMPONENT\x00\x00' + kv(b'FSTATE', b'\x00'))
    d0 = aml_wrap(b'\x12', (
        b'\x08\rDSTATE\x00\x00' +
        busarb(b'ICBID_MASTER_QUP_0', b'ICBID_SLAVE_EBI1', 0x0927C000, 0x0682) +
        busarb(b'ICBID_MASTER_APPSS_PROC', b'ICBID_SLAVE_QUP_0', 0x08D24D00, 0x02FAF080) +
        kv(b'CLOCK', aml_wrap(b'\x12', b'\x02\r' + m_ahb + b'\x00\x01')) +
        kv(b'CLOCK', aml_wrap(b'\x12', b'\x04\r' + se_clk + b'\x00' +
                              aml_const_int(8) + aml_const_int(19200000) + aml_const_int(4))) +
        tlmm(pin0, 1, 1, 1, 3, 0) +
        tlmm(pin1, 1, 1, 1, 3, 0)
    ))
    d1 = kv(b'DSTATE', b'\x01')
    d2 = kv(b'DSTATE', aml_const_int(2))
    d3 = aml_wrap(b'\x12', (
        b'\x08\rDSTATE\x00' + aml_const_int(3) +
        kv(b'CLOCK', aml_wrap(b'\x12', b'\x02\r' + se_clk + b'\x00' + aml_const_int(2))) +
        kv(b'CLOCK', aml_wrap(b'\x12', b'\x02\r' + m_ahb + b'\x00' + aml_const_int(2))) +
        busarb(b'ICBID_MASTER_APPSS_PROC', b'ICBID_SLAVE_QUP_0', 0, 0) +
        busarb(b'ICBID_MASTER_QUP_0', b'ICBID_SLAVE_EBI1', 0, 0) +
        tlmm(pin0, 0, 0, 0, 3, 0) +
        tlmm(pin1, 0, 0, 0, 3, 0)
    ))
    return aml_wrap(b'\x12', b'\x07\rDEVICE\x00\r' + dev_path + b'\x00' + comp + d0 + d1 + d2 + d3)


def find_device_op(b, name4, suffix=b'\x08_HID'):
    """Locate a DeviceOp (5B 82 PkgLength name4+suffix) -> (dev_op_off, pkglen_off, nb, dev_end)."""
    hits = []
    pos = 0
    sig = name4 + suffix
    while True:
        k = b.find(sig, pos)
        if k < 0:
            break
        for nfollow in range(4):
            p = k - (1 + nfollow) - 2
            if p >= 0 and b[p] == 0x5B and b[p + 1] == 0x82 and (b[p + 2] >> 6) == nfollow:
                plen, nb = aml_dec_pkglen(b, p + 2)
                assert nb == 1 + nfollow
                hits.append((p, p + 2, nb, p + 2 + plen))
                break
        pos = k + 1
    assert len(hits) == 1, f'Device({name4.decode()}) match count={len(hits)}'
    return hits[0]


def aml_splice_in_sb(d, enclosing_pkglen_offs, start, old_len, new_bytes):
    """Replace d[start:start+old_len] and update enclosing PkgLengths + Scope(\\_SB) + table length."""
    b = bytes(d)
    assert b[0x24] == 0x10, 'unexpected Scope(\\_SB) opcode at 0x24'
    sb_plen, sb_nb = aml_dec_pkglen(b, 0x25)
    assert b[0x25 + sb_nb:0x25 + sb_nb + 5] == b'\\_SB_', 'unexpected Scope(\\_SB) target'
    sb_end = 0x25 + sb_plen
    assert 0x25 < start and start + old_len <= sb_end, 'splice outside Scope(\\_SB)'
    delta = len(new_bytes) - old_len
    d[start:start + old_len] = new_bytes
    for off in list(enclosing_pkglen_offs) + [0x25]:
        assert off < start, f'enclosing PkgLength {off:#x} not before splice {start:#x}'
        old_plen, nb = aml_dec_pkglen(d, off)
        d[off:off + nb] = aml_enc_pkglen_fixed(old_plen + delta, nb)
    d[4:8] = len(d).to_bytes(4, 'little')


def append_sb_device(d, dev_bytes):
    """Append Scope(\\_SB) { <dev_bytes> } at top level and update DefinitionBlock length."""
    blk = aml_wrap(b'\x10', b'\\_SB_' + dev_bytes)
    d.extend(blk)
    d[4:8] = len(d).to_bytes(4, 'little')


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    src, dst = sys.argv[1], sys.argv[2]
    known_flags = {
        '--keep-uid', '--ufs-rails', '--ufs-nopep', '--ufs-dep-scm', '--pkg-fix',
        '--qpep-crs', '--pipa-qup', '--pipa-i2c15', '--pipa-bklt', '--pipa-spi4',
        '--pipa-touch-irq', '--pipa-hall', '--pipa-cdsp', '--pipa-nfc', '--pipa-camera',
        '--pipa-bt', '--pipa-btpwr', '--pipa-bt-own', '--pipa-wpwr', '--pipa-pcie',
        '--pcie-nopep', '--pipa-gpu', '--pipa-battery', '--pipa-typec', '--pipa-audio',
    }
    flags = set(sys.argv[3:])
    unknown = sorted(f for f in flags if f not in known_flags)
    if unknown:
        sys.exit(f'ERROR: unknown flag(s): {", ".join(unknown)}')
    if '--pipa-i2c15' in flags and '--pipa-bt' not in flags:
        sys.exit('ERROR: --pipa-i2c15 requires --pipa-bt (otherwise UR18 remains on GPIO 43-46 and collides with I2C5 on GPIO 44-45)')
    if '--pipa-bt' in flags and '--pipa-wpwr' in flags and '--pipa-bt-own' not in flags:
        sys.exit('ERROR: --pipa-bt with --pipa-wpwr requires --pipa-bt-own (prevents GSIV 0x27F collision between UR18 and WPWR)')
    if '--pipa-bt-own' in flags and '--pipa-bt' not in flags:
        sys.exit('ERROR: --pipa-bt-own requires --pipa-bt')
    d = bytearray(open(src, 'rb').read())
    assert d[:4] == b'DSDT', 'not a DSDT'
    n = bytes(d).count(b'QCOM05')
    d = bytearray(bytes(d).replace(b'QCOM05', b'QCOM25'))
    print(f'renamed {n} QCOM05xx -> QCOM25xx')
    # PEP0.PEPH returns the PEP's own hardware ID as a string ("ACPI\\VEN_QCOM&DEV_0519"); qcpep compares it
    # with its device ID and fails AddDevice with STATUS_NO_SUCH_DEVICE (code 31) on a mismatch.
    m = bytes(d).count(b'VEN_QCOM&DEV_05')
    d = bytearray(bytes(d).replace(b'VEN_QCOM&DEV_05', b'VEN_QCOM&DEV_25'))
    print(f'renamed {m} VEN_QCOM&DEV_05xx -> DEV_25xx string(s)')
    if '--keep-uid' not in sys.argv:
        dev = None
        i = d.find(b'GIO0')
        while i != -1 and dev is None:
            if any(d[i - b] == 0x5B and d[i - b + 1] == 0x82 for b in range(2, 6)):  # DeviceOp
                dev = i
            i = d.find(b'GIO0', i + 1)
        assert dev is not None, 'Device (GIO0) not found'
        uid = d.find(b'_UID', dev)
        assert d[uid - 1] == 0x08 and uid - dev < 200, 'unexpected _UID encoding'
        print(f'GIO0 _UID {d[uid + 4]:#x} -> 0x1')
        d[uid + 4] = 0x01
    if '--ufs-rails' in sys.argv:
        def repl_nth(buf, old, new, which):
            assert len(old) == len(new)
            offs, i = [], buf.find(old)
            while i != -1:
                offs.append(i); i = buf.find(old, i + 1)
            assert len(offs) == {b'PPP_RESOURCE_ID_LDO10_A\x00': 6, b'PPP_RESOURCE_ID_LDO3_C\x00': 59}[old], 'unexpected DSDT'
            for k in which:
                buf[offs[k]:offs[k] + len(old)] = new
        repl_nth(d, b'PPP_RESOURCE_ID_LDO10_A\x00', b'PPP_RESOURCE_ID_LDO17_A\x00', [1, 2, 3, 4, 5])
        repl_nth(d, b'PPP_RESOURCE_ID_LDO3_C\x00', b'PPP_RESOURCE_ID_LDO6_A\x00', [15, 16, 17, 18])
        print('UFS0 PEP rails: LDO10_A -> LDO17_A (x5), LDO3_C -> LDO6_A (x4)')
    if '--ufs-dep-scm' in sys.argv:
        dev = bytes(d).find(b'UFS0')
        dep = bytes(d).find(b'_DEP', dev)
        k = bytes(d).find(b'\\._SB_PEP0', dep)
        assert dev == 0x192 and 0 < dep - dev < 40 and 0 < k - dep < 16, 'unexpected DSDT layout'
        d[k + 6:k + 10] = b'SCM0'
        print('UFS0 _DEP: PEP0 -> SCM0')
    if '--ufs-nopep' in sys.argv:
        old, new = b'\\_SB.UFS0\x00', b'\\_SB.UFSZ\x00'
        assert bytes(d).count(old) == 3, 'unexpected DSDT'
        d = bytearray(bytes(d).replace(old, new))
        print('UFS0 removed from PEP config (3 entries -> \\_SB.UFSZ)')
    if '--pkg-fix' in sys.argv:
        fix = {0x3469: (61, 57), 0x3b4a: (33, 27), 0x3c431: (17, 14), 0x3c5ee: (16, 13),
               0x3c7a7: (17, 14), 0x3c964: (16, 13), 0x3cb1d: (16, 14), 0x3ccda: (15, 13)}
        for off, (old, new) in fix.items():
            assert d[off] == old and 0x12 in (d[off - 2], d[off - 3]), f'unexpected DSDT at {off:#x}'
            d[off] = new
        print('fixed 8 package element counts (PPPP, PRRP, 6x CPXC)')
    if '--pipa-qup' in sys.argv:
        # pipa uses QUP1 SE3 (i2c11 @0xA8C000: KTZ8866 backlight, haptics) - not the Kona MTP buses.
        # Repurpose IC10 (QUP1 SE1 @0xA84000) as i2c11 in place, and park I2C5/I2C8/SPI4
        # (SEs that are touch-SPI/unused on pipa) by renaming their _HID so no driver binds.
        b = bytes(d)
        def one(pat, what):
            assert b.count(pat) == 1, f'{what}: {b.count(pat)} matches'
            return b.index(pat)
        # _CRS of IC10: Memory32Fixed base + Interrupt
        crs_old = b'\x86\x09\x00\x01' + struct.pack('<II', 0xA84000, 0x4000)
        i = one(crs_old, 'IC10 mem'); d[i+4:i+8] = struct.pack('<I', 0xA8C000)
        irq_old = b'\x89\x06\x00\x01\x01' + struct.pack('<I', 0x182)
        j = b.find(irq_old, i, i + 64); assert j > 0, 'IC10 irq'; d[j+5:j+9] = struct.pack('<I', 0x184)
        # PEP descriptor of IC10: clocks + pins inside the \_SB.IC10 package
        k = one(b'\\_SB.IC10\x00', 'IC10 desc'); end = k + 1500
        n = 0
        for _ in range(2):
            c = bytes(d).find(b'gcc_qupv3_wrap1_s1_clk', k, end); assert c > 0, 'IC10 clk'
            d[c:c+22] = b'gcc_qupv3_wrap1_s3_clk'; n += 1
        pinmap = {0x27: 0x3C, 0x28: 0x3D}
        t = k
        for _ in range(4):   # D0 + D3 TLMMGPIO entries for the two pins
            t = bytes(d).find(b'TLMMGPIO\x00', t + 1, end); assert t > 0, 'IC10 TLMMGPIO'
            m = re.search(rb'\x0a([\x27\x28])', bytes(d[t:t + 16]))
            assert m, 'IC10 pin byte'
            d[t + m.start() + 1] = pinmap[m.group(1)[0]]
        # park the MTP buses
        parked = ((b'I2C8', b'QCOM2511'), (b'SPI4', b'QCOM250F')) if '--pipa-i2c15' in sys.argv else ((b'I2C5', b'QCOM2511'), (b'I2C8', b'QCOM2511'), (b'SPI4', b'QCOM250F'))
        for dev, hid in parked:  #, b'QCOM2511'), (b'SPI4', b'QCOM250F')):
            pos = bytes(d).find(dev + b'\x08_HID\x0d' + hid)
            assert pos > 0, f'{dev} _HID'
            q = pos + len(dev) + 6
            d[q:q+8] = b'QCOMFFFF'
        print('pipa QUP: IC10 -> i2c11 (0xA8C000, irq 0x184, wrap1_s3, gpio60/61); %s parked' % '/'.join(x[0].decode() for x in parked))
    if '--pipa-btpwr' in sys.argv:
        # BTH0 PEP D0/D3 votes carry Kona MTP WCN rails; pipa's QCA6390 PMU needs L16A (3.0V vddasd).
        # Swap LDO11_C (unused on pipa) -> LDO16_A in the BTH0 entries; D0 voltage 3.3V -> 3.024V.
        b = bytes(d)
        k = b.find(b'\\_SB.BTH0\x00'); k = b.find(b'\\_SB.BTH0\x00', k + 1)
        k2 = b.find(b'\\_SB.BTH0\x00', k + 1)
        k = k2 if b.find(b'LDO11_C', k2, k2 + 1500) > 0 else k
        assert k > 0, 'BTH0 desc'
        n = 0; t = k
        for _ in range(2):
            t = bytes(d).find(b'PPP_RESOURCE_ID_LDO11_C\x00', t + 1, k + 1500); assert t > 0, 'BTH0 LDO11_C'
            d[t:t + 24] = b'PPP_RESOURCE_ID_LDO16_A\x00'; n += 1
        v = bytes(d).find(struct.pack('<I', 0x328980), k, k + 1500); assert v > 0, 'BTH0 3.3V'
        d[v:v + 4] = struct.pack('<I', 0x2E2500)
        print(f'BTH0 PEP rails: LDO11_C -> LDO16_A (x{n}), 3.024V')
    if '--pipa-i2c15' in sys.argv:
        # Repurpose I2C5 (QUP0 SE4 @0x890000) as pipa i2c15 (QUP2 SE1 @0x884000: fsa4480, smb1390, hl6111r)
        b = bytes(d)
        i = b.find(b'\x86\x09\x00\x01' + struct.pack('<I', 0x890000)); assert i > 0 and b.count(b'\x86\x09\x00\x01' + struct.pack('<I', 0x890000)) == 1, 'I2C5 mem'
        d[i+4:i+8] = struct.pack('<I', 0x884000)
        j = b.find(b'\x89\x06\x00\x01\x01' + struct.pack('<I', 0x27D), i, i + 64); assert j > 0, 'I2C5 irq'
        d[j+5:j+9] = struct.pack('<I', 0x267)
        pat = b'\rDEVICE\x00\r\\_SB.I2C5\x00'; assert b.count(pat) == 1, 'I2C5 desc'; k = b.index(pat) + 9
        end = b.find(b'\rDEVICE\x00', k + 10); end = end if end > 0 else k + 1500
        for old, new in ((b'gcc_qupv3_wrap0_s4_clk', b'gcc_qupv3_wrap2_s1_clk'), (b'gcc_qupv3_wrap_0_m_ahb_clk', b'gcc_qupv3_wrap_2_m_ahb_clk'),
                         (b'ICBID_MASTER_QUP_0', b'ICBID_MASTER_QUP_2'), (b'ICBID_SLAVE_QUP_0', b'ICBID_SLAVE_QUP_2')):
            t = k; n = 0
            while True:
                c = bytes(d).find(old, t, end)
                if c < 0: break
                d[c:c+len(old)] = new; t = c + 1; n += 1
            assert n > 0, old
            print(f'  {old.decode()} -> {new.decode()} x{n}')
        t = k; n = 0
        while True:
            t = bytes(d).find(b'TLMMGPIO\x00', t + 1, end)
            if t < 0: break
            m = re.search(rb'\x0a([\x33\x34])', bytes(d[t:t + 16])); assert m, 'I2C5 pin'
            d[t + m.start() + 1] = {0x33: 0x2C, 0x34: 0x2D}[m.group(1)[0]]; n += 1
        assert n == 4, f'I2C5 TLMMGPIO {n}'
        print('pipa i2c15: I2C5 -> 0x884000, irq 0x267, wrap2_s1, QUP_2, gpio44/45')
    if '--qpep-crs' in sys.argv:
        # QualcommPEP (SM8250 build) needs the RSC DRV2 window and AOP MSGRAM as PEP0 memory
        # resources. Replace 4 PEP0 interrupts unused by QualcommPEP (0xA1,0x1A5,0x40,0x41;
        # 36 bytes) with 3 Memory32Fixed descriptors (36 bytes) - same length, in place.
        ints = b''.join(b'\x89\x06\x00' + bytes([f]) + b'\x01' + struct.pack('<I', v)
                        for f, v in [(0x01, 0xA1), (0x03, 0x1A5), (0x01, 0x40), (0x01, 0x41)])
        mem = b''.join(b'\x86\x09\x00\x01' + struct.pack('<II', a, n)
                       for a, n in [(0x18220000, 0x10000), (0x0C300000, 0x400), (0x0C300400, 0xC00)])
        assert len(ints) == len(mem) == 36 and bytes(d).count(ints) == 1, 'PEP0 _CRS pattern not found'
        d = bytearray(bytes(d).replace(ints, mem))
        print('PEP0 _CRS: 4 interrupts -> RSC DRV2 0x18220000 + AOP MSGRAM 0x0C300000 memory')
    if '--pipa-spi4' in sys.argv:
        # Repurpose SPI4 (Kona QUP2 SE17 @0x88C000) as pipa touch SPI: QUP0 SE4 @0x990000,
        # GIC SPI 0x25D -> GSIV 0x27D, gcc_qupv3_wrap0_s4_clk, pins gpio8-11 func qup4 (1).
        b = bytes(d)
        mem = b'\x86\x09\x00\x01' + struct.pack('<II', 0x88C000, 0x4000)
        assert b.count(mem) == 1, 'SPI4 mem'; i = b.index(mem); d[i+4:i+8] = struct.pack('<I', 0x990000)
        j = b.find(b'\x89\x06\x00\x01\x01' + struct.pack('<I', 0x27C), i, i + 64); assert j > 0, 'SPI4 irq'
        d[j+5:j+9] = struct.pack('<I', 0x27D)
        pat = b'\rDEVICE\x00\r\\_SB.SPI4\x00'; assert b.count(pat) == 1, 'SPI4 desc'; k = b.index(pat) + 9
        end = b.find(b'\rDEVICE\x00', k + 10); end = end if end > 0 else k + 2000
        n = 0; t = k
        while True:
            c = bytes(d).find(b'gcc_qupv3_wrap0_s3_clk', t, end)
            if c < 0: break
            d[c:c+22] = b'gcc_qupv3_wrap0_s4_clk'; t = c + 1; n += 1
        assert n > 0, 'SPI4 clk'
        pins = 0; t = k
        while True:
            t = bytes(d).find(b'TLMMGPIO\x00\x12', t + 1, end)
            if t < 0: break
            q = t + 9   # 12 len 06 0a PIN ... 0a FUNC
            e = bytes(d[q:q + 12])
            assert e[2] == 0x06 and e[3] == 0x0a and e[4] in (0x90, 0x91, 0x92, 0x93), e.hex()
            d[q + 4] = e[4] - 0x90 + 8
            fo = q + 7 if (e[5] in (0x00, 0x01) and e[6] == 0x0a) else None   # pin, One/Zero, ByteConst func
            if fo is not None and d[fo] == 0x02: d[fo] = 0x01
            pins += 1
        assert pins >= 4, f'SPI4 pins {pins}'
        hid = b'SPI4\x08_HID\x0dQCOMFFFF'
        if bytes(d).count(hid) == 1:
            h = bytes(d).index(hid) + 10; d[h:h+8] = b'QCOM250F'
        # _DEP {PEP0, QGP0, MMU0} -> {PEP0, PEP0, PEP0}: no GPI-DMA/SMMU driver runs, so the device would
        # stay held forever. qcspi falls back to FIFO mode like qci2c.
        dep = b'SPI4' 
        q = bytes(d).find(b'_DEP\x12', bytes(d).index(b'SPI4\x08_HID'))
        seg = bytes(d[q:q + 40]); a = seg.find(b'_SB_QGP0'); m = seg.find(b'_SB_MMU0')
        assert 0 < a < 40 and 0 < m < 40, seg.hex()
        d[q + a:q + a + 8] = b'_SB_PEP0'; d[q + m:q + m + 8] = b'_SB_PEP0'
        print(f'pipa touch SPI: SPI4 -> 0x990000, irq 0x27D, wrap0_s4 x{n}, gpio8-11 ({pins} TLMM entries)')
    if '--pipa-bt' in sys.argv:
        # Bluetooth UART: Kona UR18 (0xC8C000, QUP2 SE3 descriptor) -> pipa uart6 = QUP0 SE6 @0x998000,
        # GIC SPI 607 -> GSIV 0x27F, gcc_qupv3_wrap0_s6_clk, ICB QUP_0. Pins gpio16-19 are set by pipapwr.
        b = bytes(d)
        mem = b'\x86\x09\x00\x01' + struct.pack('<II', 0xC8C000, 0x4000)
        assert b.count(mem) == 1, 'UR18 mem'; i = b.index(mem); d[i+4:i+8] = struct.pack('<I', 0x998000)
        j = b.find(b'\x89\x06\x00\x01\x01' + struct.pack('<I', 0x269), i, i + 64); assert j > 0, 'UR18 irq'
        d[j+5:j+9] = struct.pack('<I', 0x27F)
        pat = b'\rDEVICE\x00\r\\_SB.UR18\x00'; assert b.count(pat) == 1, 'UR18 desc'; k = b.index(pat) + 9
        end = b.find(b'\rDEVICE\x00', k + 10); end = end if end > 0 else k + 1500
        for old, new in ((b'gcc_qupv3_wrap2_s3_clk', b'gcc_qupv3_wrap0_s6_clk'), (b'gcc_qupv3_wrap_2_m_ahb_clk', b'gcc_qupv3_wrap_0_m_ahb_clk'),
                         (b'ICBID_MASTER_QUP_2', b'ICBID_MASTER_QUP_0'), (b'ICBID_SLAVE_QUP_2', b'ICBID_SLAVE_QUP_0')):
            t = k; n = 0
            while True:
                c = bytes(d).find(old, t, end)
                if c < 0: break
                d[c:c+len(old)] = new; t = c + 1; n += 1
            assert n > 0, old
        # TLMMGPIO entries: Kona uart18 pins gpio43-46 (pipa i2c15 lives on 44/45!) -> uart6 gpio16-19 (qup6 = func 1 too)
        t = k; n = 0
        while True:
            t = bytes(d).find(b'TLMMGPIO\x00', t + 1, end)
            if t < 0: break
            m = re.search(rb'\x0a([\x2b-\x2e])', bytes(d[t:t + 16])); assert m, 'UR18 pin byte'
            d[t + m.start() + 1] = m.group(1)[0] - 0x2B + 16; n += 1
        assert n >= 4, 'UR18 TLMMGPIO'
        print(f'pipa bt: UR18 -> uart6 0x998000, irq 0x27F, wrap0_s6, QUP_0, pins 43-46 -> 16-19 ({n} entries)')
    if '--pipa-bt-own' in sys.argv:
        # qcuart can't power uart6 without qcpep's private P-state interface; pipapwr drives SE6 itself.
        # Park UR18 (so qcuart never touches SE6) and BTH0 (its _DEP on UR18 would never resolve).
        for dev, hid in ((b'UR18', b'QCOM2518'), (b'BTH0', b'QCOM2571')):
            pos = bytes(d).find(dev + b'\x08_HID\x0d' + hid)
            assert pos > 0 and bytes(d).count(dev + b'\x08_HID\x0d' + hid) == 1, f'{dev} _HID'
            q = pos + len(dev) + 6; d[q:q+8] = b'QCOMFFFF'
        # a parked ACPI device still claims its _CRS interrupt: give UR18 back its Kona IRQ so WPWR owns 0x27F
        b = bytes(d); irq = b'\x89\x06\x00\x01\x01' + struct.pack('<I', 0x27F)
        assert b.count(irq) == 1, 'UR18 irq 0x27F'
        i = b.index(irq); d[i+5:i+9] = struct.pack('<I', 0x269)
        print('pipa bt-own: UR18 and BTH0 parked (pipapwr drives uart6 directly), UR18 irq back to 0x269')
    if '--pipa-pcie' in sys.argv:
        # PCIe0 is brought up by our UEFI PcieInitDxe. qcppx (QPPX) is not used: drop it from PCI0 _DEP.
        # Kona PCI0 PEP D0 drives gpio36 (pipa: display DVDD enable) -> point that entry at gpio80
        # (CLKREQ#, function pci_e0 = 1, pull-up), which is what pipa wants there anyway.
        b = bytes(d)
        dev = b.find(b'PCI0\x08_DEP')
        assert dev > 0 and b.count(b'PCI0\x08_DEP') == 1, 'PCI0 _DEP'
        q = b.find(b'QPPX', dev, dev + 64); assert q > 0, 'PCI0 _DEP QPPX'
        dep2 = b'WPWR' if '--pipa-wpwr' in flags else b'PEP0'
        d[q:q+4] = dep2
        cca_pat = b'\x14\x08_CCA\x00\xa4\x01'
        cca_win = b[dev:dev + 256]
        assert cca_win.count(cca_pat) == 1, 'PCI0 _CCA'
        cpos = dev + cca_win.index(cca_pat)
        d[cpos + len(cca_pat) - 1] = 0
        n = 0; k = 0
        while True:
            k = bytes(d).find(b'\\_SB.PCI0\x00', k + 1)
            if k < 0: break
            end = bytes(d).find(b'\rDEVICE\x00', k + 12); end = end if end > 0 else k + 4000
            t = k
            while True:
                t = bytes(d).find(b'TLMMGPIO\x00', t + 1, end)
                if t < 0: break
                m = re.search(rb'\x0a\x24', bytes(d[t:t + 16]))
                if m: d[t + m.start() + 1] = 80; n += 1
        print(f'pipa pcie: PCI0 _DEP QPPX -> {dep2.decode()}, PCI0._CCA -> 0, {n} PEP TLMM gpio36 -> gpio80')
    if '--pcie-nopep' in sys.argv:
        old, new = b'\\_SB.PCI0\x00', b'\\_SB.PCIZ\x00'
        cnt = bytes(d).count(old)
        assert cnt == 3, f'unexpected DSDT (PCI0 PEP count={cnt})'
        d = bytearray(bytes(d).replace(old, new))
        print('PCI0 removed from PEP config (3 entries -> \\_SB.PCIZ)')
    if '--pipa-gpu' in sys.argv:
        # 1. Fix SC8180X/SM8150 physical bases in \_SB.GPU0._CRS (ABUF & BBUF) for SM8250:
        #    KGSL 3D0 0x03D00000, GMU 0x03D60000, GPU_CC 0x03D90000, PDC cfg/seq 0x0B290000/0x0B490000.
        #    (AINF/BINF resource order, ENGS/EBUF topology, and PMCL P004 670 MHz OPP are already valid.)
        # 2. Repoint PEP0 GPU0 DISPLAY (Component 0) FSTATE 1 TLMMGPIO pin 0x08 -> 0x42 (pipa gpio66
        #    sde_te/mdp_vsync per vendor_boot_01.dts & mainline dts) to protect Touch SPI (GPIO 8-11).
        b = bytes(d)
        sig = b'GPU0\x08_HID\rQCOM253A\x00'
        assert b.count(sig) == 1, 'GPU0 device'
        dev_name = b.index(sig)
        op_pos = pkg_start = None
        for nlen in range(1, 5):
            p = dev_name - nlen - 2
            if p >= 0 and b[p] == 0x5B and b[p + 1] == 0x82 and (b[p + 2] >> 6) == nlen - 1:
                op_pos = p
                pkg_start = p + 2
                break
        assert op_pos is not None, 'GPU0 DeviceOp'
        b0 = b[pkg_start]
        nfollow = b0 >> 6
        if nfollow == 0:
            pkglen = b0 & 0x3F
        else:
            pkglen = b0 & 0x0F
            for idx in range(nfollow):
                pkglen |= b[pkg_start + 1 + idx] << (4 + 8 * idx)
        gpu_end = pkg_start + pkglen
        assert gpu_end <= len(d), 'GPU0 PkgLength'
        gpu_slice = b[op_pos:gpu_end]
        gpu_bases = (
            (0x02C00000, 0x03D00000, 0x0003F010, 2, 'KGSL 3D0'),
            (0x02C60000, 0x03D60000, 0x0003F000, 2, 'GMU'),
            (0x02C90000, 0x03D90000, 0x00009000, 2, 'GPU_CC'),
            (0x0B280000, 0x0B290000, 0x0000FFFF, 1, 'PDC_CFG (ABUF)'),
            (0x0B480000, 0x0B490000, 0x00010000, 1, 'PDC_SEQ (ABUF)'),
        )
        patched_bases = 0
        for old_base, new_base, expected_len, expected_cnt, label in gpu_bases:
            old_le = struct.pack('<I', old_base)
            new_le = struct.pack('<I', new_base)
            desc_old = b'\x86\x09\x00\x01' + old_le + struct.pack('<I', expected_len)
            assert gpu_slice.count(old_le) == expected_cnt, f'GPU0 {label} base count {gpu_slice.count(old_le)}'
            assert gpu_slice.count(desc_old) == expected_cnt, f'GPU0 {label} Memory32Fixed count'
            pos = op_pos
            for _ in range(expected_cnt):
                hit = bytes(d).find(desc_old, pos, gpu_end)
                assert hit >= 0, f'GPU0 {label} hit'
                d[hit + 4:hit + 8] = new_le
                pos = hit + len(desc_old)
                patched_bases += 1
        assert patched_bases == 8
        assert bytes(d[op_pos:gpu_end]).count(struct.pack('<I', 0x0B290000)) == 2
        assert bytes(d[op_pos:gpu_end]).count(struct.pack('<I', 0x0B490000)) == 2

        sde_te_gpio = 66  # 0x42 (gpio66 mdp_vsync)
        assert sde_te_gpio not in (8, 9, 10, 11, 36)
        pep_gpu_pat = b'\rDEVICE\x00\r\\_SB.GPU0\x00'
        pos = 0
        comp0_slices = []
        other_tlmm = 0
        while True:
            k = b.find(pep_gpu_pat, pos, op_pos)
            if k < 0:
                break
            nxt = b.find(b'\rDEVICE\x00', k + len(pep_gpu_pat), op_pos)
            end = nxt if nxt > 0 else op_pos
            comp_off = b.find(b'\rCOMPONENT\x00', k, k + 64)
            assert comp_off > 0, f'PEP0 GPU0 COMPONENT at {k:#x}'
            if b[comp_off + 11] == 0x00:
                comp0_slices.append((k, end))
            else:
                other_tlmm += b.count(b'TLMMGPIO\x00', k, end)
            pos = k + 1
        assert len(comp0_slices) == 1 and other_tlmm == 0, f'PEP0 GPU0 comp0={len(comp0_slices)} other_tlmm={other_tlmm}'
        c0_start, c0_end = comp0_slices[0]
        tlmm_pat = b'TLMMGPIO\x00\x12\x09\x06\x0a\x08\x01'
        assert b.count(b'TLMMGPIO\x00', c0_start, c0_end) == 2, 'PEP0 GPU0 DISPLAY TLMMGPIO count'
        assert b.count(tlmm_pat, c0_start, c0_end) == 2, 'PEP0 GPU0 DISPLAY TLMMGPIO pin 0x08 count'
        t = c0_start
        for _ in range(2):
            hit = bytes(d).find(tlmm_pat, t, c0_end)
            assert hit >= 0
            d[hit + 13] = sde_te_gpio
            t = hit + len(tlmm_pat)
        print(f'pipa gpu: GPU0 _CRS SM8250 bases ({patched_bases} edits); PEP0 DISPLAY TLMMGPIO 0x08 -> {sde_te_gpio:#x} (x2)')
    if '--pipa-battery' in sys.argv:
        # 1. Update pipa battery design capacity/energy/voltages (8840 mAh, 34300 mWh, 3400..4370 mV,
        #    single-cell PM8150B Li-Ion) in-place cleanly preserving AML package counts/types.
        batt_patches = (
            (b'BFCC\x0b' + struct.pack('<H', 0x8598), b'BFCC\x0b' + struct.pack('<H', 0x85FC), 'BFCC 34300 mWh'),
            (b'VNOM\x0b' + struct.pack('<H', 0x0ED8), b'VNOM\x0b' + struct.pack('<H', 0x0F28), 'VNOM 3880 mV'),
            (b'VLOW\x0b' + struct.pack('<H', 0x0CE4), b'VLOW\x0b' + struct.pack('<H', 0x0DAC), 'VLOW 3500 mV'),
            (b'EMPT\x0b' + struct.pack('<H', 0x0C80), b'EMPT\x0b' + struct.pack('<H', 0x0D48), 'EMPT 3400 mV'),
            (b'BVLO\x0b' + struct.pack('<H', 0x0BB8), b'BVLO\x0b' + struct.pack('<H', 0x0C1C), 'BVLO 3100 mV'),
            (b'VDD1\x0b' + struct.pack('<H', 0x10FE), b'VDD1\x0b' + struct.pack('<H', 0x1112), 'VDD1 4370 mV'),
            (b'BCT1\x12\x16\x0a\x0b' + struct.pack('<H', 0x10FE), b'BCT1\x12\x16\x0a\x0b' + struct.pack('<H', 0x1112), 'PMBT.BCT1[0] 4370 mV'),
        )
        for old, new, label in batt_patches:
            assert bytes(d).count(old) == 1, f'battery {label} count={bytes(d).count(old)}'
            pos = bytes(d).index(old)
            d[pos:pos + len(old)] = new

        # 2. Unpark & repurpose I2C8 as i2c16 (QUP2 SE2 @0x888000, GIC SPI 584 -> GSIV 0x268,
        #    gcc_qupv3_wrap2_s2_clk, gcc_qupv3_wrap_2_m_ahb_clk, ICB QUP_2, TLMM gpio48/49 func 1).
        b = bytes(d)
        i2c8_hid_pos = None
        for hid in (b'QCOMFFFF', b'QCOM2511'):
            sig = b'I2C8\x08_HID\r' + hid
            if b.count(sig) == 1:
                i2c8_hid_pos = b.index(sig) + 10
                break
        assert i2c8_hid_pos is not None, 'I2C8 _HID not found'
        d[i2c8_hid_pos:i2c8_hid_pos + 8] = b'QCOM2511'

        mem_i2c8 = b'\x86\x09\x00\x01' + struct.pack('<II', 0x0089C000, 0x00004000)
        assert bytes(d).count(mem_i2c8) == 1, 'I2C8 mem'
        mi = bytes(d).index(mem_i2c8)
        d[mi + 4:mi + 8] = struct.pack('<I', 0x00888000)
        ji = bytes(d).find(b'\x89\x06\x00\x01\x01' + struct.pack('<I', 0x0280), mi, mi + 64)
        assert ji > 0, 'I2C8 irq 0x280'
        d[ji + 5:ji + 9] = struct.pack('<I', 0x0268)

        pat_i2c8 = b'\rDEVICE\x00\r\\_SB.I2C8\x00'
        assert bytes(d).count(pat_i2c8) == 1, 'PEP0 I2C8 desc'
        k = bytes(d).index(pat_i2c8) + 9
        end = bytes(d).find(b'\rDEVICE\x00', k + 10)
        end = end if end > 0 else k + 1500
        for old, new in (
            (b'gcc_qupv3_wrap0_s7_clk', b'gcc_qupv3_wrap2_s2_clk'),
            (b'gcc_qupv3_wrap_0_m_ahb_clk', b'gcc_qupv3_wrap_2_m_ahb_clk'),
            (b'ICBID_MASTER_QUP_0', b'ICBID_MASTER_QUP_2'),
            (b'ICBID_SLAVE_QUP_0', b'ICBID_SLAVE_QUP_2'),
        ):
            t, cnt = k, 0
            while True:
                c = bytes(d).find(old, t, end)
                if c < 0:
                    break
                d[c:c + len(old)] = new
                t = c + 1
                cnt += 1
            assert cnt == 2, f'I2C8 PEP {old.decode()} cnt={cnt}'
        t, cnt = k, 0
        while True:
            t = bytes(d).find(b'TLMMGPIO\x00', t + 1, end)
            if t < 0:
                break
            m = re.search(rb'\x0a([\x62\x63])', bytes(d[t:t + 16]))
            assert m, 'I2C8 TLMMGPIO pin'
            d[t + m.start() + 1] = {0x62: 48, 0x63: 49}[m.group(1)[0]]
            cnt += 1
        assert cnt == 4, f'I2C8 TLMMGPIO cnt={cnt}'

        # 3. Append \_SB.CHG0 (ACPI\PIPA2597: bq2597x/sc8551 @i2c16:0x66, 400 kHz, IRQ TLMM gpio68).
        assert b'PIPA2597' not in bytes(d), 'PIPA2597 already present'
        chg0_dep = aml_wrap(b'\x12', b'\x02\\._SB_I2C8\\._SB_GIO0')
        chg0_crs = aml_resource_template(
            aml_i2c_serial_bus_v2(0x0066, 400000, b'\\_SB.I2C8') +
            aml_gpio_int_gio0(68)
        )
        chg0_body = (
            b'CHG0'
            b'\x08_HID\rPIPA2597\x00'
            b'\x08_UID\x01'
            b'\x08_DEP' + chg0_dep +
            b'\x14\x09_STA\x00\xa4\x0a\x0f'
            b'\x08_CRS' + chg0_crs
        )
        append_sb_device(d, aml_wrap(b'\x5b\x82', chg0_body))
        print('pipa battery: PMBT/BFCC 8840mAh/34300mWh (3.40..4.37V); I2C8 -> i2c16 (0x888000, irq 0x268, wrap2_s2, gpio48/49); added \\_SB.CHG0 (PIPA2597 @0x66, gpio68)')

    if '--pipa-typec' in sys.argv:
        # 1. Verify & update UCP0 / CON0, PTCC LDO2_A, and URS0 for pipa Type-C / PD / DP Alt-Mode.
        ucp0_op, ucp0_pkglen_off, _, ucp0_end = find_device_op(bytes(d), b'UCP0')
        ucp0_slice = bytes(d[ucp0_op:ucp0_end])
        assert b'UCP0\x08_HID\rQCOM257D\x00' in ucp0_slice, 'UCP0 _HID QCOM257D'
        assert b'_DEP\x12\x16\x02\\._SB_PEP0\\._SB_PTCC' in ucp0_slice, 'UCP0 _DEP PEP0+PTCC'
        assert b'CCOT\x02' in ucp0_slice and b'HPDF\x03' in ucp0_slice, 'UCP0 CCOT/HPDF'

        # Verify URS0 matches pipa SM8250 DWC3 (0x0A600000, QCOM2597, IRQs 0xA5/0xA3/0x211/0x20F/0x20E).
        urs0_op, _, _, urs0_end = find_device_op(bytes(d), b'URS0', suffix=b'\x14\x2cURSI')
        assert bytes(d).count(b'QCOM2597\x00') >= 1 and bytes(d).count(struct.pack('<II', 0x0A600000, 0x000FFFFF)) == 1, 'URS0 QCOM2597/0xA600000'
        for irq_val in (0xA5, 0xA3, 0x211, 0x20F, 0x20E):
            assert bytes(d).find(struct.pack('<I', irq_val), urs0_op, urs0_end) > 0, f'URS0 irq {irq_val:#x}'

        # Align PTCC LDO2_A vote in PEP0 (LPCC + LPCD) to pipa 3.1V (3100000 uV = 0x002F4D60).
        ptcc_hits = 0
        t = 0
        while True:
            k = bytes(d).find(b'\rDEVICE\x00\r\\_SB.PTCC\x00', t)
            if k < 0:
                break
            pat_v = b'PPP_RESOURCE_ID_LDO2_A\x00\x01\x0c' + struct.pack('<I', 0x002EE000)
            vpos = bytes(d).find(pat_v, k, k + 200)
            assert vpos > 0, f'PTCC LDO2_A 3.072V at {k:#x}'
            d[vpos + len(pat_v) - 4:vpos + len(pat_v)] = struct.pack('<I', 0x002F4D60)
            ptcc_hits += 1
            t = k + 1
        assert ptcc_hits == 2, f'PTCC PEP LDO2_A count={ptcc_hits}'

        # CON0._DSD: update key 0x06 source PDO (5V/3A DRP|USB_COMM|DRD = 0x2601912C),
        # key 0x07 sink PDOs (5V/3A = 0x2601912C, 5-9V/5A variable = 0x8B4191F4),
        # key 0x08 DP Alt-Mode SVID 0xFF01 VDO 0x00001C46.
        b = bytes(d)
        con0_k = b.find(b'CON0\x08_ADR\x00', ucp0_op, ucp0_end)
        assert con0_k > 0 and b[con0_k - 4:con0_k - 2] == b'\x5b\x82', 'CON0 DeviceOp'
        con0_op = con0_k - 4
        con0_pkglen_off = con0_op + 2
        con0_plen, _ = aml_dec_pkglen(b, con0_pkglen_off)
        con0_end = con0_pkglen_off + con0_plen

        dsd_hdr = b.find(b'_DSD\x12', con0_op, con0_end)
        assert dsd_hdr > 0, 'CON0 _DSD'
        dsd_pkglen_off = dsd_hdr + 5
        _, dsd_nb = aml_dec_pkglen(b, dsd_pkglen_off)
        dsd_inner_op = dsd_pkglen_off + dsd_nb + 1 + 20  # NumElements(1) + ToUUID Buffer(20)
        assert b[dsd_inner_op] == 0x12, f'CON0 _DSD inner pkg at {dsd_inner_op:#x}: {b[dsd_inner_op:dsd_inner_op+4].hex()}'
        dsd_inner_pkglen_off = dsd_inner_op + 1

        # Key 0x06 in-place (VarPackage(1) { 0x00019096 } -> { 0x2601912C })
        src_old = b'\x12\x0c\x02\x0a\x06\x13\x07\x01\x0c' + struct.pack('<I', 0x00019096)
        src_new = b'\x12\x0c\x02\x0a\x06\x13\x07\x01\x0c' + struct.pack('<I', 0x2601912C)
        assert b.count(src_old, con0_op, con0_end) == 1, 'CON0 key 0x06 source PDO'
        si = b.index(src_old, con0_op, con0_end)
        d[si:si + len(src_old)] = src_new

        # Key 0x08 in-place (SVID 0xFF01, VDO 0x3C86 -> 0x1C46)
        dp_old = b'\x12\x0d\x02\x0a\x08\x12\x08\x02\x0b\x01\xff\x0b' + struct.pack('<H', 0x3C86)
        dp_new = b'\x12\x0d\x02\x0a\x08\x12\x08\x02\x0b\x01\xff\x0b' + struct.pack('<H', 0x1C46)
        assert bytes(d).count(dp_old, con0_op, con0_end) == 1, 'CON0 key 0x08 DP Alt-Mode'
        di = bytes(d).index(dp_old, con0_op, con0_end)
        d[di:di + len(dp_old)] = dp_new

        # Key 0x07 splice: 3 sink PDOs -> 2 sink PDOs (0x2601912C 5V/3A, 0x8B4191F4 5-9V/5A)
        sink_old = (b'\x12\x16\x02\x0a\x07\x12\x11\x03' +
                    b''.join(b'\x0c' + struct.pack('<I', v) for v in (0x0001912C, 0x0002D0C8, 0x0003C096)))
        sink_inner = aml_wrap(b'\x12', b'\x02' + b''.join(b'\x0c' + struct.pack('<I', v) for v in (0x2601912C, 0x8B4191F4)))
        sink_new = aml_wrap(b'\x12', b'\x02\x0a\x07' + sink_inner)
        assert bytes(d).count(sink_old, con0_op, con0_end) == 1, 'CON0 key 0x07 sink PDOs'
        ki = bytes(d).index(sink_old, con0_op, con0_end)
        aml_splice_in_sb(d, [ucp0_pkglen_off, con0_pkglen_off, dsd_pkglen_off, dsd_inner_pkglen_off],
                         ki, len(sink_old), sink_new)

        # 2. CFSA (FSA04480 on \_SB.I2C5 @ 0x42, 400 kHz, explicit _STA = 0x0F).
        cfsa_op, cfsa_pkglen_off, _, cfsa_end = find_device_op(bytes(d), b'CFSA')
        cfsa_m = re.search(rb'\x00\x01\x06\x00(?:.{4})[\x42\x43]\x00\\_SB\.I2C5\x00', bytes(d[cfsa_op:cfsa_end]))
        assert cfsa_m, 'CFSA I2cSerialBusV2'
        ci = cfsa_op + cfsa_m.start()
        d[ci + 4:ci + 8] = struct.pack('<I', 400000)
        d[ci + 8] = 0x42
        if b'\x5fSTA' not in bytes(d[cfsa_op:cfsa_end]):
            sta_aml = b'\x14\x09_STA\x00\xa4\x0a\x0f'
            aml_splice_in_sb(d, [cfsa_pkglen_off], cfsa_end, 0, sta_aml)

        # 3. Free GSIV 0x269 from UR18 if UR18 still claims 0x269 (e.g. --pipa-bt-own or standalone --pipa-typec).
        ur18_op, _, _, ur18_end = find_device_op(bytes(d), b'UR18')
        ur18_irq = b'\x89\x06\x00\x01\x01' + struct.pack('<I', 0x0269)
        if ur18_irq in bytes(d[ur18_op:ur18_end]):
            assert bytes(d).count(b'\x89\x06\x00\x01\x01' + struct.pack('<I', 0x026A)) == 0, '0x26A already used'
            ui = bytes(d).index(ur18_irq, ur18_op, ur18_end)
            d[ui + 5:ui + 9] = struct.pack('<I', 0x026A)
            sta_pat = b'\x14\x09_STA\x00\xa4\x0a\x0b'
            si = bytes(d).index(sta_pat, ur18_op, ur18_end)
            d[si + 8] = 0x00

        # 4. Insert \_SB.IC17 (QUP2 SE3 @0x88C000, GSIV 0x269, wrap2_s3, QUP_2, gpio52/53) in PEP0.BSRC
        #    (copied from I2C8 descriptor layout with COMPONENT0 empty F0 matching QualcommPEP reviewed_ic_f0).
        b = bytes(d)
        assert b'\\_SB.IC17\x00' not in b, 'PEP0 \\_SB.IC17 already present'
        i2c8_bsrc_start = b.index(b'\rDEVICE\x00\r\\_SB.I2C8\x00') - 4
        i2c8_bsrc_plen, _ = aml_dec_pkglen(b, i2c8_bsrc_start + 1)
        ic17_bsrc = bytearray(b[i2c8_bsrc_start:i2c8_bsrc_start + 1 + i2c8_bsrc_plen])
        ic17_bsrc = bytearray(bytes(ic17_bsrc).replace(b'\\_SB.I2C8\x00', b'\\_SB.IC17\x00', 1))
        assert b'\\_SB.IC17\x00' in ic17_bsrc, 'IC17 path replace'
        if b'ICBID_MASTER_QUP_0' in ic17_bsrc:
            repls = (
                (b'ICBID_MASTER_QUP_0', b'ICBID_MASTER_QUP_2'),
                (b'ICBID_SLAVE_QUP_0', b'ICBID_SLAVE_QUP_2'),
                (b'gcc_qupv3_wrap_0_m_ahb_clk', b'gcc_qupv3_wrap_2_m_ahb_clk'),
                (b'gcc_qupv3_wrap0_s7_clk', b'gcc_qupv3_wrap2_s3_clk'),
            )
            pinmap = {0x62: 52, 0x63: 53}
        else:
            assert '--pipa-battery' in sys.argv and b'ICBID_MASTER_QUP_2' in ic17_bsrc, 'IC17 template state'
            repls = ((b'gcc_qupv3_wrap2_s2_clk', b'gcc_qupv3_wrap2_s3_clk'),)
            pinmap = {48: 52, 49: 53}
        for old, new in repls:
            assert len(old) == len(new) and bytes(ic17_bsrc).count(old) == 2, f'IC17 template {old}'
            ic17_bsrc = bytearray(bytes(ic17_bsrc).replace(old, new))
        for req in (b'ICBID_MASTER_QUP_2', b'ICBID_SLAVE_QUP_2', b'gcc_qupv3_wrap_2_m_ahb_clk', b'gcc_qupv3_wrap2_s3_clk'):
            assert bytes(ic17_bsrc).count(req) == 2, f'IC17 final {req}'
        t = 0
        pins_upd = 0
        while True:
            t = bytes(ic17_bsrc).find(b'TLMMGPIO\x00', t + 1)
            if t < 0:
                break
            m = re.search(rb'\x12\x0a\x06\x0a(.)', bytes(ic17_bsrc[t:t + 16]), re.S)
            assert m and m.group(1)[0] in pinmap, 'IC17 TLMMGPIO pin'
            ic17_bsrc[t + m.start() + 4] = pinmap[m.group(1)[0]]
            pins_upd += 1
        assert pins_upd == 4, f'IC17 TLMMGPIO cnt={pins_upd}'

        pep_scope_op = bytes(d).index(b'\\._SB_PEP0\x14\x0bBSMD\x00') - 4
        assert bytes(d)[pep_scope_op] == 0x10, 'PEP0 ScopeOp'
        pep_pkglen_off = pep_scope_op + 1
        bsrc_name = bytes(d).index(b'\x08BSRC\x12', pep_scope_op)
        bsrc_pkglen_off = bsrc_name + 6
        bsrc_plen, bsrc_nb = aml_dec_pkglen(d, bsrc_pkglen_off)
        bsrc_cnt_off = bsrc_pkglen_off + bsrc_nb
        assert d[bsrc_cnt_off] == 0x08, f'BSRC NumElements={d[bsrc_cnt_off]}'
        d[bsrc_cnt_off] = 0x09
        bsrc_end = bsrc_pkglen_off + bsrc_plen
        aml_splice_in_sb(d, [pep_pkglen_off, bsrc_pkglen_off], bsrc_end, 0, bytes(ic17_bsrc))

        # 5. Append \_SB.IC17 (i2c17 QCOM2511) and \_SB.REDR (PIPA5169 PS5169 @0x28, 400 kHz).
        assert b'IC17\x08_HID' not in bytes(d) and b'PIPA5169' not in bytes(d), 'IC17/PIPA5169 already present'
        ic17_crs = aml_resource_template(
            b'\x86\x09\x00\x01' + struct.pack('<II', 0x0088C000, 0x00004000) +
            b'\x89\x06\x00\x01\x01' + struct.pack('<I', 0x0269)
        )
        ic17_body = (
            b'IC17'
            b'\x08_HID\rQCOM2511\x00'
            b'\x06\\._SB_PSUB_SUB'
            b'\x08_UID\x0a\x11'
            b'\x08_DEP' + aml_wrap(b'\x12', b'\x01\\._SB_PEP0') +
            b'\x08_CCA\x00'
            b'\x14\x09_STA\x00\xa4\x0a\x0f'
            b'\x08_CRS' + ic17_crs
        )
        append_sb_device(d, aml_wrap(b'\x5b\x82', ic17_body))

        redr_crs = aml_resource_template(aml_i2c_serial_bus_v2(0x0028, 400000, b'\\_SB.IC17'))
        redr_body = (
            b'REDR'
            b'\x08_HID\rPIPA5169\x00'
            b'\x08_UID\x01'
            b'\x08_DEP' + aml_wrap(b'\x12', b'\x01\\._SB_IC17') +
            b'\x14\x09_STA\x00\xa4\x0a\x0f'
            b'\x08_CRS' + redr_crs
        )
        append_sb_device(d, aml_wrap(b'\x5b\x82', redr_body))
        print('pipa typec: CON0 src=5V/3A sink=5V/3A+5-9V/5A DP=0xFF01/0x1C46; PTCC LDO2_A=3.1V; CFSA @I2C5:0x42 400kHz (_STA=0x0F); added \\_SB.IC17 (0x88C000, irq 0x269, wrap2_s3, gpio52/53) + \\_SB.REDR (PIPA5169 @0x28)')

    if '--pipa-bklt' in sys.argv:
        # Append Scope(\\_SB){Device(BKLT) _HID PIPA8866, I2C 0x11 @400k on \\_SB.IC10} (KTZ8866 backlight).
        # AML compiled from acpi/pipa_bklt.asl; top-level terms may be appended to a DSDT.
        bk = bytes.fromhex('1045055c5f53425f5b824c04424b4c54085f4849440d504950413838363600085f5549440114095f53544100a40a0f085f43525311210a1e8e1900020001020000010600801a060011005c5f53422e49433130007900')
        assert b'PIPA8866' not in bytes(d)
        d = bytearray(bytes(d) + bk); d[4:8] = len(d).to_bytes(4, 'little')
        # pipa fsa4480 sits at 0x42 (DTB), Kona MTP CFSA says 0x43
        fsa_100k = b'\xa0\x86\x01\x00\x43\x00\\_SB.I2C5'
        fsa_400k = b'\x80\x1a\x06\x00\x42\x00\\_SB.I2C5'
        if bytes(d).count(fsa_100k) == 1:
            i = bytes(d).index(fsa_100k); d[i + 4] = 0x42
        else:
            assert '--pipa-typec' in sys.argv and bytes(d).count(fsa_400k) == 1, 'CFSA i2c'
        print('pipa: added \\_SB.BKLT (KTZ8866 @IC10:0x11); CFSA 0x42')
    if '--pipa-wpwr' in sys.argv:
        # Append \\_SB.WPWR (PIPA6390): pipapwr drives QCA6390 WLAN_EN (gpio20) / BT_EN (gpio21), uart6 pins.
        # compiled from acpi/pipa_wpwr.asl (adds _CRS Interrupt 0x27F = uart6 for the BT HCI transport)
        wp = bytes.fromhex('1041045c5f53425f5b823857505752085f4849440d504950413633393000085f5549440114095f53544100a40a0f085f435253110e0a0b89060001017f0200007900')
        assert b'PIPA6390' not in bytes(d)
        d = bytearray(bytes(d) + wp); d[4:8] = len(d).to_bytes(4, 'little')
        print('pipa: added \\_SB.WPWR (PIPA6390)')
    if '--pipa-audio' in sys.argv:
        # Audio bring-up (QUP0 I2C1/I2C3 + quad AW88261 AMP0..AMP3 + AUDD SPI4 cleanup):
        # - Keep I2C1 (0x27A) and I2C3 (0x27C) collision-free with SPI4 (moved to 0x27D / wrap0_s4 by --pipa-spi4),
        #   I2C5 (--pipa-i2c15), I2C8 (--pipa-battery), IC10 (--pipa-qup), and IC17 (--pipa-typec).
        # - Note ADSP memory map (0x8BB00000, 0x2500000) fits in UEFI MemoryMapLib PIL Reserved (0x86200000..0x92700000).
        b = bytes(d)
        assert b'I2C1\x08_HID' not in b and b'I2C3\x08_HID' not in b and b'PIPA8826' not in b, \
            'audio I2C1/I2C3/PIPA8826 already present'
        assert b'\\_SB.I2C1\x00' not in b and b'\\_SB.I2C3\x00' not in b, 'PEP0 I2C1/I2C3 already present'
        assert struct.pack('<I', 0x027A) not in b, 'GSIV 0x27A already claimed'
        if '--pipa-spi4' in sys.argv:
            assert struct.pack('<I', 0x027C) not in b, 'GSIV 0x27C conflict (expected freed by --pipa-spi4)'
        elif struct.pack('<I', 0x027C) in b:
            print('pipa audio warning: GSIV 0x27C still claimed (pass --pipa-spi4 to move SPI4 to 0x27D)')

        # 1. Clear Kona AUDD._CRS legacy claim on \\_SB.SPI4 (touch SPI).
        adsp_dev, adsp_plen_off, _, _ = find_device_op(b, b'ADSP', b'\x08_DEP')
        slm1_dev, slm1_plen_off, _, slm1_end = find_device_op(b, b'SLM1', b'\x08_ADR')
        adcm_dev, adcm_plen_off, _, adcm_end = find_device_op(b, b'ADCM', b'\x06\\._SB_PSUB')
        audd_dev, audd_plen_off, _, audd_end = find_device_op(b, b'AUDD', b'\x08_ADR')
        assert adsp_dev < slm1_dev < adcm_dev < audd_dev < audd_end <= adcm_end <= slm1_end
        crs_sig = b'_CRS\x00\x08RBUF\x11'
        crs_sig_off = b.index(crs_sig, audd_dev, audd_end)
        crs_op_off = b.rindex(b'\x14', audd_dev, crs_sig_off)
        crs_plen_off = crs_op_off + 1
        _, crs_nb = aml_dec_pkglen(b, crs_plen_off)
        assert crs_plen_off + crs_nb == crs_sig_off
        buf_op_off = crs_sig_off + len(crs_sig) - 1
        assert d[buf_op_off] == 0x11
        buf_plen, _ = aml_dec_pkglen(b, buf_op_off + 1)
        old_buf = bytes(d[buf_op_off:buf_op_off + 1 + buf_plen])
        assert b'\\_SB.SPI4\x00' in old_buf and old_buf.endswith(b'\x79\x00'), 'AUDD._CRS SPI4 check'
        aml_splice_in_sb(
            d,
            [adsp_plen_off, slm1_plen_off, adcm_plen_off, audd_plen_off, crs_plen_off],
            buf_op_off,
            1 + buf_plen,
            aml_resource_template(b''),
        )

        # 2. Add \\_SB.I2C1 and \\_SB.I2C3 to \\_SB.PEP0.BSRC.
        qup_specs = (
            (b'I2C1', 1, 0x00984000, 0x027A, b'gcc_qupv3_wrap0_s1_clk', 4, 5),
            (b'I2C3', 3, 0x0098C000, 0x027C, b'gcc_qupv3_wrap0_s3_clk', 119, 120),
        )
        bsrc_adds = b''.join(
            aml_qup0_bsrc_entry(b'\\_SB.' + name4, se_clk, p0, p1)
            for name4, _, _, _, se_clk, p0, p1 in qup_specs
        )
        b = bytes(d)
        pep_scope_op = b.index(b'\\._SB_PEP0\x14\x0bBSMD\x00') - 4
        assert b[pep_scope_op] == 0x10, 'PEP0 ScopeOp'
        pep_pkglen_off = pep_scope_op + 1
        bsrc_name = b.index(b'\x08BSRC\x12', pep_scope_op)
        bsrc_pkglen_off = bsrc_name + 6
        bsrc_plen, bsrc_nb = aml_dec_pkglen(b, bsrc_pkglen_off)
        bsrc_cnt_off = bsrc_pkglen_off + bsrc_nb
        assert 0x08 <= d[bsrc_cnt_off] <= 0xFD, f'BSRC NumElements={d[bsrc_cnt_off]}'
        d[bsrc_cnt_off] += len(qup_specs)
        aml_splice_in_sb(d, [pep_pkglen_off, bsrc_pkglen_off], bsrc_pkglen_off + bsrc_plen, 0, bsrc_adds)

        # 3. Expose \\_SB.I2C1 (QUP0 SE1) and \\_SB.I2C3 (QUP0 SE3).
        for name4, uid, mmio_base, gsiv, _, _, _ in qup_specs:
            append_sb_device(d, aml_qup_ctrl(name4, uid, mmio_base, gsiv))

        # 4. Append the 4 AW88261 smart speaker amplifier nodes (ACPI\\PIPA8826, _UID 0..3).
        amp_specs = (
            (b'AMP0', 0, b'I2C1', 0x36, 144, 129, 0, 1),
            (b'AMP1', 1, b'I2C1', 0x37, 62, None, 1, 1),
            (b'AMP2', 2, b'I2C3', 0x34, 6, 7, 2, 0),
            (b'AMP3', 3, b'I2C3', 0x35, 78, 92, 3, 0),
        )
        for name4, uid, ctrl4, i2c_addr, rst_gpio, int_gpio, ch, rx_slot in amp_specs:
            crs_items = aml_i2c_serial_bus_v2(i2c_addr, 400000, b'\\_SB.' + ctrl4) + aml_gpio_io_gio0(rst_gpio)
            if int_gpio is not None:
                crs_items += aml_gpio_int_gio0(int_gpio)
            dsd = aml_dsd_props((
                (b'channel', ch),
                (b'rx_slot', rx_slot),
                (b'reset-gpio', rst_gpio),
                (b'i2c-addr', i2c_addr),
            ))
            dep = aml_wrap(b'\x12', b'\x02\\._SB_' + ctrl4 + b'\\._SB_GIO0')
            body = (
                name4 +
                b'\x08_HID\rPIPA8826\x00' +
                b'\x08_UID' + aml_const_int(uid) +
                b'\x08_DEP' + dep +
                b'\x14\x09_STA\x00\xa4\x0a\x0f' +
                b'\x08_CRS' + aml_resource_template(crs_items) +
                dsd
            )
            append_sb_device(d, aml_wrap(b'\x5b\x82', body))
        arpc_op, _, _, arpc_end = find_device_op(bytes(d), b'ARPC', suffix=b'\x08_DEP')
        arpc_mmu = bytes(d).find(b'_SB_MMU0', arpc_op, arpc_end)
        assert arpc_mmu > 0, 'ARPC _DEP _SB_MMU0'
        d[arpc_mmu:arpc_mmu + 8] = b'_SB_PEP0'
        adsp_op, _, _, adsp_end = find_device_op(bytes(d), b'ADSP', suffix=b'\x08_DEP')
        adsp_arpc = bytes(d).find(b'_SB_ARPC', adsp_op, adsp_end)
        assert adsp_arpc > 0, 'ADSP _DEP _SB_ARPC'
        d[adsp_arpc:adsp_arpc + 8] = b'_SB_PEP0'
        print('pipa audio: cleared AUDD->SPI4 _CRS; added I2C1 (0x984000, irq 0x27A, s1, gpio4/5), I2C3 (0x98C000, irq 0x27C, s3, gpio119/120), AMP0..AMP3 (PIPA8826)')
    if '--pipa-touch-irq' in sys.argv:
        # Append TLMM GPIO 39 GpioInt (Edge, ActiveHigh, Exclusive, PullDefault) to \_SB.SPI4._CRS
        # and add \_SB.GIO0 to \_SB.SPI4._DEP so qcgpio8250 starts before nt36532spi binds GPIO 39.
        b = bytes(d)
        spi4_op, spi4_plen_off, _, spi4_end = find_device_op(b, b'SPI4')
        dep_off = b.find(b'_DEP\x12', spi4_op, spi4_end)
        assert dep_off > 0, 'SPI4 _DEP not found'
        dep_seg = b[dep_off:dep_off + 40]
        if b'_SB_GIO0' not in dep_seg:
            first_pep = dep_seg.find(b'_SB_PEP0')
            second_pep = dep_seg.find(b'_SB_PEP0', first_pep + 8) if first_pep >= 0 else -1
            if second_pep > 0:
                d[dep_off + second_pep:dep_off + second_pep + 8] = b'_SB_GIO0'
            else:
                qgp = dep_seg.find(b'_SB_QGP0')
                assert qgp > 0, f'SPI4 _DEP slot for GIO0 not found: {dep_seg.hex()}'
                d[dep_off + qgp:dep_off + qgp + 8] = b'_SB_GIO0'

        b = bytes(d)
        spi4_op, spi4_plen_off, _, spi4_end = find_device_op(b, b'SPI4')
        crs_sig = b'_CRS\x00\x08RBUF\x11'
        crs_sig_off = b.index(crs_sig, spi4_op, spi4_end)
        crs_op_off = b.rindex(b'\x14', spi4_op, crs_sig_off)
        crs_plen, crs_nb = aml_dec_pkglen(b, crs_op_off + 1)
        assert crs_op_off + 1 + crs_nb == crs_sig_off, 'SPI4 _CRS MethodOp layout'
        buf_op_off = crs_sig_off + len(crs_sig) - 1
        assert b[buf_op_off] == 0x11, 'SPI4 RBUF BufferOp'
        buf_plen, buf_nb = aml_dec_pkglen(b, buf_op_off + 1)
        old_buf = b[buf_op_off:buf_op_off + 1 + buf_plen]
        assert old_buf.endswith(b'\x79\x00'), 'SPI4 RBUF EndTag'
        # Decode RBUF size integer (1 byte for ByteConst/Zero/One, 2 bytes for 0x0A xx, 3 for 0x0B xxxx)
        size_off = buf_op_off + 1 + buf_nb
        sz_op = b[size_off]
        if sz_op in (0x00, 0x01):
            items_off = size_off + 1
        elif sz_op == 0x0A:
            items_off = size_off + 2
        elif sz_op == 0x0B:
            items_off = size_off + 3
        else:
            raise AssertionError(f'unexpected SPI4 RBUF size opcode {sz_op:#x}')
        old_items = b[items_off:buf_op_off + 1 + buf_plen - 2]  # strip EndTag 79 00
        touch_irq_gpio = aml_gpio_int_gio0(39, int_io_flags=0x0001, pin_cfg=0x00, debounce=0)
        assert touch_irq_gpio not in old_items, 'SPI4 GPIO 39 GpioInt already present'
        se4_irq = b'\x89\x06\x00\x01\x01' + struct.pack('<I', 0x27D)
        if se4_irq in old_items:
            idx_27d = old_items.index(se4_irq)
            new_items = old_items[:idx_27d] + touch_irq_gpio + old_items[idx_27d:]
        else:
            new_items = old_items + touch_irq_gpio
        new_rbuf = aml_resource_template(new_items)
        new_crs = aml_wrap(b'\x14', b'_CRS\x00\x08RBUF' + new_rbuf + b'\xa4RBUF')
        aml_splice_in_sb(d, [spi4_plen_off], crs_op_off, 1 + crs_plen, new_crs)
        print('pipa touch-irq: placed GPIO 39 GpioInt first in \\_SB.SPI4._CRS (Edge/ActiveHigh/PullDefault); added \\_SB.GIO0 to _DEP')
    if '--pipa-hall' in sys.argv:
        # Append \_SB.HALL (ACPI\PIPA0C0D: magnetic Hall cover sensor / Lid on TLMM GPIO 110).
        # GpioInt: Edge, ActiveBoth, ExclusiveAndWake, PullUp, 15ms (1500 * 10us) debounce.
        # GpioIo:  Exclusive, PullUp, InputOnly, 15ms (1500 * 10us) debounce.
        assert b'PIPA0C0D' not in bytes(d) and b'HALL\x08_HID' not in bytes(d), 'PIPA0C0D / HALL already present'
        hall_crs = aml_resource_template(
            aml_gpio_int_gio0(110, int_io_flags=0x0015, pin_cfg=0x01, debounce=1500) +
            aml_gpio_io_gio0(110, int_io_flags=0x0001, pin_cfg=0x01, debounce=1500)
        )
        hall_body = (
            b'HALL'
            b'\x08_HID\rPIPA0C0D\x00'
            b'\x08_UID\x00'
            b'\x08_DEP' + aml_wrap(b'\x12', b'\x01\\._SB_GIO0') +
            b'\x14\x09_STA\x00\xa4\x0a\x0f'
            b'\x08_CRS' + hall_crs
        )
        append_sb_device(d, aml_wrap(b'\x5b\x82', hall_body))
        print('pipa hall: added \\_SB.HALL (PIPA0C0D, GPIO 110 GpioInt ActiveBoth/Wake + GpioIo InputOnly, 15ms debounce)')
    if '--pipa-cdsp' in sys.argv:
        # Add Alias (\_SB.PSUB, _SUB) to \_SB.PILC (ACPI\QCOM251B) so PIL/CDSP/ADSP extension INFs
        # matching ACPI\VEN_QCOM&DEV_251B&SUBSYS_MTP08250 bind cleanly.
        b = bytes(d)
        pilc_op, pilc_plen_off, _, pilc_end = find_device_op(b, b'PILC')
        sub_alias = b'\x06\\._SB_PSUB_SUB'
        if sub_alias not in b[pilc_op:pilc_end]:
            aml_splice_in_sb(d, [pilc_plen_off], pilc_end, 0, sub_alias)
            print('pipa cdsp: added Alias (\\_SB.PSUB, _SUB) to \\_SB.PILC (QCOM251B)')
    if '--pipa-nfc' in sys.argv:
        # Opt-in NFC node \_SB.NFC0 (nq@28 on \_SB.I2C1 @ 400 kHz). Requires --pipa-audio (which exposes I2C1).
        # Deliberately omits GPIO 110 (nq-firm on generic SM8250) because pipa wires GPIO 110 to HALL.
        b = bytes(d)
        assert b'I2C1\x08_HID' in b, '--pipa-nfc requires --pipa-audio (\\_SB.I2C1 not present)'
        assert b'NFC0\x08_HID' not in b and b'NXP10001' not in b, 'NFC0 / NXP10001 already present'
        nfc_crs = aml_resource_template(aml_i2c_serial_bus_v2(0x0028, 400000, b'\\_SB.I2C1'))
        nfc_body = (
            b'NFC0'
            b'\x08_HID\rNXP10001\x00'
            b'\x08_CID\rPIPA0NFC\x00'
            b'\x08_UID\x00'
            b'\x08_DEP' + aml_wrap(b'\x12', b'\x01\\._SB_I2C1') +
            b'\x14\x09_STA\x00\xa4\x0a\x0f'
            b'\x08_CRS' + nfc_crs
        )
        append_sb_device(d, aml_wrap(b'\x5b\x82', nfc_body))
        print('pipa nfc: added \\_SB.NFC0 (NXP10001 / PIPA0NFC @I2C1:0x28, 400kHz, GPIO 110 untouched)')
    if '--pipa-camera' in sys.argv:
        # Opt-in safe Spectra 380 camera _STA/_DEP helper: verify CAMP/MPCS/VFE0/CAMS/CAMF/CAMI
        # and ensure explicit _STA=0x0F on MPCS (QCOM25A4) and VFE0 (QCOM2528).
        sta_aml = b'\x14\x09_STA\x00\xa4\x0a\x0f'
        added_sta = []
        for dev_name, expected_hid in (
            (b'CAMP', b'QCOM2535'),
            (b'MPCS', b'QCOM25A4'),
            (b'VFE0', b'QCOM2528'),
            (b'CAMS', b'QCOM2529'),
            (b'CAMF', b'QCOM2506'),
            (b'CAMI', b'QCOM25A5'),
        ):
            b = bytes(d)
            op, plen_off, _, end = find_device_op(b, dev_name, suffix=b'\x08_DEP')
            dev_slice = b[op:end]
            assert expected_hid in dev_slice, f'camera {dev_name.decode()} expected {expected_hid.decode()}'
            assert b'\x06\\._SB_PSUB_SUB' in dev_slice, f'camera {dev_name.decode()} missing _SUB'
            if dev_name in (b'MPCS', b'VFE0') and b'_STA' not in dev_slice:
                aml_splice_in_sb(d, [plen_off], end, 0, sta_aml)
                added_sta.append(dev_name.decode())
        print(f'pipa camera: verified CAMP/MPCS/VFE0/CAMS/CAMF/CAMI (_DEP/_SUB ok); added _STA=0x0F to {added_sta}')
    # Post-patch sanity check: verify no two distinct active (non-parked) devices claim the same GSIV or MMIO base
    b_final = bytes(d)
    def _enclosing_active_device(buf, off):
        dp = off
        while True:
            dp = buf.rfind(b'\x5b\x82', 0, dp)
            if dp < 0:
                return None
            _, nb = aml_dec_pkglen(buf, dp + 2)
            ns = dp + 2 + nb
            if ns + 4 <= len(buf) and all(32 <= c < 127 for c in buf[ns:ns + 4]):
                dev_slice = buf[dp:min(len(buf), dp + 512)]
                if b'\x08_HID\rQCOMFFFF' in dev_slice or b'\x14\x09_STA\x00\xa4\x00' in dev_slice or b'\x08_STA\x00' in dev_slice:
                    return None
                return buf[ns:ns + 4].decode('ascii', 'replace')
        return None

    seen_gsivs = {}
    pos = 0
    irq_tag = b'\x89\x06\x00\x01\x01'
    while True:
        idx = b_final.find(irq_tag, pos)
        if idx == -1:
            break
        gsiv = int.from_bytes(b_final[idx + 5:idx + 9], 'little')
        dname = _enclosing_active_device(b_final, idx)
        if dname is not None:
            if gsiv in seen_gsivs and seen_gsivs[gsiv] != dname:
                raise AssertionError(f'Post-patch GSIV collision: 0x{gsiv:X} claimed by {seen_gsivs[gsiv]} and {dname}')
            seen_gsivs[gsiv] = dname
        pos = idx + 9

    seen_mmio = {}
    pos = 0
    mem_tag = b'\x86\x09\x00\x01'
    while True:
        idx = b_final.find(mem_tag, pos)
        if idx == -1:
            break
        base = int.from_bytes(b_final[idx + 4:idx + 8], 'little')
        dname = _enclosing_active_device(b_final, idx)
        if dname is not None and base != 0:
            if base in seen_mmio and seen_mmio[base] != dname:
                raise AssertionError(f'Post-patch MMIO collision: 0x{base:X} claimed by {seen_mmio[base]} and {dname}')
            seen_mmio[base] = dname
        pos = idx + 12
    print(f'post-patch sanity check: {len(seen_gsivs)} active GSIV(s), {len(seen_mmio)} active MMIO base(s) unique')
    d[9] = 0
    d[9] = (-sum(d)) & 0xFF
    assert sum(d) & 0xFF == 0 and len(d) == int.from_bytes(d[4:8], 'little')
    open(dst, 'wb').write(d)
    print(f'wrote {dst} ({len(d)} bytes, checksum ok)')

if __name__ == '__main__':
    main()
