"""Cross-check the firmware codec and shared phone fixtures. Run from repository root."""
import ctypes as c
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from google.protobuf.json_format import MessageToDict

fixture = Path('docs/refactor/fixtures/report-v3.json')
ble = Path('components/ble_gatt')
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)
    (path/'lwip').mkdir()
    (path/'freertos').mkdir()
    (path/'lwip/sockets.h').write_text('#include <sys/socket.h>\n')
    (path/'freertos/FreeRTOS.h').touch()
    (path/'esp_err.h').write_text('typedef int esp_err_t;\n#define ESP_OK 0\n')
    (path/'esp_eth.h').write_text('typedef void *esp_eth_handle_t;\n')
    (path/'esp_mac.h').write_text(
        '#define ESP_MAC_ETH 2\nint esp_read_mac(uint8_t *mac, int type);\n')
    (path/'sdkconfig.h').write_text('#define CONFIG_ETHERGALLOP_S3_BOARD_V067_YB 1\n')
    (path/'ethergallop_version.h').write_text('#define ETHERGALLOP_FIRMWARE_VERSION "v1.0.0"\n')
    lldp = Path('components/lldp/lldp.c').read_text()
    (path/'lldp_checks.h').write_text(
        lldp[lldp.index('static const lldp_org_specific_hdr_t *ieee8021_tlv'):lldp.index('static void lldp_rx_task')])
    route = Path('components/netdiag/route_probe.c').read_text()
    (path/'route_checks.h').write_text(
        route[route.index('static uint32_t s_origin_last_link_id'):route.index('static void publish_report')] +
        route[route.index('static void complete_report'):route.index('static bool resolve_target')] +
        route[route.index('bool route_probe_copy_report'):route.index('esp_err_t route_probe_register_report_cb')])
    includes = ['-Icomponents/'+x+'/include' for x in
                ('netdiag', 'connect', 'lldp', 'net_headers', 'ptp_probe', 'board_profile')]
    cc = ['cc', '-std=c11', '-Wall', '-Werror', '-I'+tmp, '-I'+str(ble)]
    subprocess.run(cc + includes + ['-I'+str(ble/'generated'), '-I'+str(ble/'nanopb'),
                    '-Icomponents/lldp', 'components/lldp/lldp_tlv.c', 'tests/report_source.c',
                    ble/'report_encode.c', ble/'generated/report.pb.c',
                    ble/'nanopb/pb_common.c', ble/'nanopb/pb_encode.c', '-o', path/'encode'], check=True)
    data = [bytes.fromhex(line) for line in subprocess.check_output([path/'encode'], text=True).splitlines()]
    subprocess.run(['protoc', '-Iprotocol', '--python_out='+tmp, 'protocol/report.proto'], check=True)
    sys.path.insert(0, tmp)
    import report_pb2 as pb

    l2 = pb.Section.FromString(data.pop()).ptp
    assert l2.link_id == 1 and not l2.address_id and l2.detected
    sections = [pb.Section.FromString(raw) for raw in data]
    assert len(sections) == 24
    for i, decoded in enumerate(sections):
        tag = decoded.DESCRIPTOR.fields_by_name[decoded.WhichOneof('payload')].number
        if 4 <= i < 8:
            assert tag == 9 and decoded.clear and data[i] == b'\x48\x01'
        else:
            assert tag == i % 8 + 1
    assert sections[0].connection.enabled and not sections[0].connection.link_up
    assert not sections[0].connection.ipv6.HasField('prefix_length')
    assert sections[1].identity.device_name == 'Lab 🔌'
    for section in sections[1::8]:
        assert section.identity.ethernet_mac == bytes.fromhex('02000abcdeff')
    saved = sections[9].identity
    assert (saved.ping_ipv4, saved.ping_ipv6, saved.dns_tcp_host) == ('192.0.2.1', '2001:db8::1', 'new.example')
    assert len(sections[17].identity.dns_tcp_host) == 253
    assert not sections[2].ipv4.ping_target and not sections[2].ipv4.dns_tcp_host
    assert sections[2].ipv4.state == pb.Family.NOT_APPLICABLE
    assert not sections[2].ipv4.HasField('started_ms') and not sections[2].ipv4.HasField('ping_gateway')
    v4 = sections[10].ipv4
    assert (v4.ping_target, v4.dns_tcp_host) == ('192.0.2.2', 'old.example')
    assert sections[19].ipv6.ping_target == '2001:db8::1'
    assert v4.started_ms == 970 and v4.run_id == 2 and v4.state == pb.Family.PENDING
    assert v4.ping_gateway.state == pb.DONE and v4.ping_gateway.received == 0 and v4.ping_gateway.loss_pct == 100
    assert v4.ping1111.state == pb.RUNNING and v4.tcp_google80.state == pb.WAITING
    assert v4.ping_google.state == pb.FAILED and v4.ping_google.reason == pb.DNS
    assert sections[12].options.address_id == 11 and not sections[12].options.raw_options
    assert sections[13].lldp.system_name == b'lab\xff'
    assert sections[13].lldp.vlan_name == b'Lab' and sections[13].lldp.pvid == 2
    assert sections[21].lldp.vlan_name == b'' and sections[21].lldp.pvid == 2
    assert sections[14].route.link_id == sections[13].lldp.link_id == 1
    clock = sections[15].ptp
    assert clock.address_id == 11 and not clock.link_id
    assert clock.HasField('offset_ns') and clock.offset_ns == 0 and not clock.HasField('rate_ppb')
    assert clock.local_ptp_time_ns == 9007199254740993 and len(clock.local_id) == 8
    assert sections[16].connection.ipv6.prefix_length == 64
    v4, v6 = sections[18].ipv4, sections[19].ipv6
    assert v4.state == v6.state == pb.Family.COMPLETE and v6.HasField('started_ms') and not v6.started_ms
    assert v4.tcp_google80.state == pb.SKIPPED and v4.tcp_google80.reason == pb.CAPTIVE_PORTAL
    assert v6.ping_gateway.reason == pb.NO_GATEWAY and v6.ping1111.reason == pb.SETUP
    assert v6.ping_google.reason == pb.TIMEOUT and v6.pmtud.reason == pb.IO and v6.pmtud.error == -9
    assert v6.external_ip.address == b'2001:db8::2' and not v6.HasField('captive_portal')
    options = sections[20].options.raw_options
    assert len(options) == 16 and options[-1].original_length == 36
    assert options[-1].value == bytes([1, 0, 255]) + bytes(29)
    assert len(sections[22].route.hops) == 64 and sections[22].route.hops[-1].ttl == 64
    print('Partial IPv4 section:', len(data[10]), 'bytes')

    subprocess.run(cc + ['-shared', '-fPIC', ble/'report_frame.c', '-o', path/'frame.so'], check=True)
    lib = c.CDLL(str(path/'frame.so'))
    lib.report_frame.argtypes = [c.c_void_p, c.c_uint16, c.c_int, c.c_uint32, c.c_char_p,
                                 c.c_size_t, c.c_size_t]
    lib.report_frame.restype = c.c_size_t
    lib.report_request.argtypes = [c.c_char_p, c.c_size_t]
    lib.report_request.restype = c.c_bool
    invalid = ['', '03', '0309', '0201', '030000']
    for request in invalid:
        raw = bytes.fromhex(request)
        assert not lib.report_request(raw, len(raw))
    for section in range(9):
        assert lib.report_request(bytes([3, section]), 2)
    frame = c.create_string_buffer(512)

    def fragment(mtu, section, revision, payload):
        frames = []
        offset = 0
        while offset < len(payload):
            n = lib.report_frame(frame, mtu, section, revision, payload, len(payload), offset)
            assert n == min(mtu-3, 512, len(payload)-offset+10)
            wire = frame.raw[:n]
            assert struct.unpack_from('<BBIHH', wire) == (3, section, revision, offset, len(payload))
            assert wire[10:] == payload[offset:offset+n-10]
            frames.append(wire.hex())
            offset += n-10
        return frames

    for mtu in (23, 100, 517):
        for i, payload in enumerate(data):
            fragment(mtu, i % 8 + 1, 0xffffffff, payload)
        fragment(mtu, 7, 1, bytes(8192))
    for mtu, section, rev, total, offset in [(23, 0, 7, 4, 0), (23, 1, 0, 4, 0), (22, 1, 1, 4, 0),
                                            (23, 1, 7, 4, 4), (23, 9, 7, 4, 0), (517, 1, 7, 8193, 0)]:
        assert lib.report_frame(frame, mtu, section, rev, bytes(8193), total, offset) == 0

    def example(index, revision, mtu=23):
        section = index % 8 + 1
        return dict(section=section, revision=revision, mtu=mtu,
                    frames=fragment(mtu, section, revision, data[index]),
                    expected=MessageToDict(sections[index]))

    examples = dict(service='01', notify='0C', write='0D', refreshAll='0300', refreshLldp='0306',
                    invalidWrites=invalid, initial=[example(i, 6) for i in range(8, 16)],
                    dualStack=[example(i, 7, 517) for i in (16, 18, 19, 20, 22)],
                    linkLoss=[example(i, 7 if i in (5, 7) else 8) for i in (0, 2, 3, 4, 5, 6, 7)],
                    lldpWithdrawal=example(5, 7))
    assert examples['lldpWithdrawal']['frames'] == ['030607000000000002004801']
    if sys.argv[1:] == ['--update-fixtures']:
        fixture.write_text(json.dumps(examples, ensure_ascii=False, indent=2) + '\n')
    assert json.loads(fixture.read_text()) == examples
