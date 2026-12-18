// Package netif supplies the network-interface layer pion asks for, for hosts
// where the operating system refuses to hand it over.
//
// On HarmonyOS a third-party app is denied NETLINK_ROUTE, so every address
// enumeration that goes through netlink fails with
//
//	route ip+net: netlinkrib: permission denied
//
// pion's stdnet.NewNet() enumerates interfaces eagerly and therefore fails,
// which makes ice.NewAgent fail with "failed to create network". Every media
// edge this process builds — the screen share publisher above all — then has no
// transport at all, while the browser's own camera capture keeps working because
// Chromium enumerates interfaces outside the app sandbox. The viewer only ever
// sees "no available media route".
//
// The fallback below reads what the sandbox does allow: /sys/class/net for the
// interface list, flags and index, and an AF_INET socket ioctl (SIOCGIFADDR,
// SIOCGIFNETMASK) for the IPv4 addresses. None of it touches netlink.
package netif

import (
	"bytes"
	"errors"
	"fmt"
	"log/slog"
	"net"
	"os"
	"strconv"
	"strings"
	"sync"
	"unsafe"

	"github.com/pion/transport/v5"
	"github.com/pion/transport/v5/stdnet"
	"github.com/pion/webrtc/v4"
	"golang.org/x/sys/unix"
)

// ifreq is the kernel's struct ifreq on 64-bit Linux/OHOS: a 16-byte name
// followed by a 24-byte union. Only the sockaddr_in member is ever read here.
const ifreqSize = 40

// sockaddrInAddrOffset is IFNAMSIZ (16) plus the family and port fields of
// struct sockaddr_in (4).
const sockaddrInAddrOffset = 20

// Net is a transport.Net whose interface list was resolved without netlink.
// Every other operation is delegated to the standard implementation, which
// needs no interface table.
type Net struct {
	*stdnet.Net

	interfaces []*transport.Interface
}

// Interfaces returns the interfaces resolved at construction time.
func (n *Net) Interfaces() ([]*transport.Interface, error) {
	return n.interfaces, nil
}

// InterfaceByIndex returns the interface with the given kernel index.
func (n *Net) InterfaceByIndex(index int) (*transport.Interface, error) {
	for _, ifc := range n.interfaces {
		if ifc.Index == index {
			return ifc, nil
		}
	}
	return nil, fmt.Errorf("%w: index=%d", transport.ErrInterfaceNotFound, index)
}

// InterfaceByName returns the interface with the given name.
func (n *Net) InterfaceByName(name string) (*transport.Interface, error) {
	for _, ifc := range n.interfaces {
		if ifc.Name == name {
			return ifc, nil
		}
	}
	return nil, fmt.Errorf("%w: %s", transport.ErrInterfaceNotFound, name)
}

// Address is one interface/address pair, for callers that only need the
// addresses an invitation can point at.
type Address struct {
	Address string
	Name    string
}

// IPv4 reports one entry per interface that carries an IPv4 network.
func (n *Net) IPv4() []Address {
	list := make([]Address, 0, len(n.interfaces))
	for _, ifc := range n.interfaces {
		if ifc.Flags&net.FlagUp == 0 || ifc.Flags&net.FlagLoopback != 0 {
			continue
		}
		addrs, err := ifc.Addrs()
		if err != nil {
			continue
		}
		for _, addr := range addrs {
			network, ok := addr.(*net.IPNet)
			if !ok {
				continue
			}
			ip := network.IP.To4()
			if ip == nil || ip.IsLoopback() || ip.IsUnspecified() {
				continue
			}
			list = append(list, Address{Address: ip.String(), Name: ifc.Name})
		}
	}
	return list
}

// applyOnce guards the probe below: the interface table is resolved once per
// process, because every edge in a session shares it.
var (
	applyOnce sync.Once
	applied   *Net
)

// Apply installs the fallback on settings, but only when the standard
// enumeration is actually broken. Hosts that can enumerate normally are left
// exactly as they were, so this changes nothing outside the sandboxed case.
func Apply(settings *webrtc.SettingEngine) {
	if settings == nil {
		return
	}
	applyOnce.Do(func() {
		if _, err := stdnet.NewNet(); err == nil {
			return
		} else {
			slog.Debug("network interface enumeration needs the sysfs fallback", "error", err)
		}
		resolved, err := New()
		if err != nil {
			slog.Warn("network interface fallback failed", "error", err)
			return
		}
		applied = resolved
		slog.Info("network interfaces resolved without netlink",
			"event", "netif-fallback", "interfaces", len(resolved.interfaces),
			"addresses", resolved.describe())
	})
	if applied != nil {
		settings.SetNet(applied)
	}
}

// describe renders the resolved addresses for the log line above, so a capture
// test can show which interface ICE was actually given.
func (n *Net) describe() []string {
	values := make([]string, 0, len(n.interfaces))
	for _, ifc := range n.interfaces {
		addrs, _ := ifc.Addrs()
		parts := make([]string, 0, len(addrs))
		for _, addr := range addrs {
			parts = append(parts, addr.String())
		}
		values = append(values, ifc.Name+"("+strings.Join(parts, ",")+")")
	}
	return values
}

// New enumerates interfaces, preferring the standard path and falling back to
// sysfs, then to SIOCGIFCONF when the filesystem is also closed off.
func New() (*Net, error) {
	if interfaces, err := standard(); err == nil && len(interfaces) > 0 {
		return &Net{Net: &stdnet.Net{}, interfaces: interfaces}, nil
	}
	fd, err := unix.Socket(unix.AF_INET, unix.SOCK_DGRAM|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		return nil, fmt.Errorf("open ioctl socket: %w", err)
	}
	defer unix.Close(fd)
	interfaces, sysErr := sysfs()
	if sysErr == nil && len(interfaces) > 0 {
		return &Net{Net: &stdnet.Net{}, interfaces: interfaces}, nil
	}
	interfaces, ioctlErr := ioctlInterfaces(fd)
	if ioctlErr == nil && len(interfaces) > 0 {
		return &Net{Net: &stdnet.Net{}, interfaces: interfaces}, nil
	}
	return nil, errors.Join(sysErr, ioctlErr)
}

// standard uses the Go runtime's own enumeration, which is what every platform
// except a sandboxed one can do.
func standard() ([]*transport.Interface, error) {
	list, err := net.Interfaces()
	if err != nil {
		return nil, err
	}
	interfaces := make([]*transport.Interface, 0, len(list))
	for _, item := range list {
		addrs, err := item.Addrs()
		if err != nil {
			return nil, err
		}
		wrapped := transport.NewInterface(item)
		for _, addr := range addrs {
			wrapped.AddAddress(addr)
		}
		interfaces = append(interfaces, wrapped)
	}
	return interfaces, nil
}

// ifconf is the kernel's struct ifconf: an int length followed by a pointer to
// the caller's ifreq array.
type ifconf struct {
	length uint32
	_      uint32
	buffer uintptr
}

// ioctlInterfaces asks the kernel for the interface list with SIOCGIFCONF.
//
// This is the path that survives a sandbox which denies both NETLINK_ROUTE and
// /sys/class/net: it needs nothing but an AF_INET socket and one ioctl, and the
// request returns names and IPv4 addresses together.
func ioctlInterfaces(fd int) ([]*transport.Interface, error) {
	buffer := make([]byte, 4096)
	for attempt := 0; ; attempt++ {
		request := ifconf{length: uint32(len(buffer)), buffer: uintptr(unsafe.Pointer(&buffer[0]))}
		if _, _, errno := unix.Syscall(unix.SYS_IOCTL, uintptr(fd), uintptr(unix.SIOCGIFCONF),
			uintptr(unsafe.Pointer(&request))); errno != 0 {
			return nil, fmt.Errorf("SIOCGIFCONF: %w", errno)
		}
		// A full buffer means the kernel truncated the list; retry once larger.
		if int(request.length)+ifreqSize > len(buffer) && attempt < 4 {
			buffer = make([]byte, len(buffer)*2)
			continue
		}
		byName := make(map[string]*transport.Interface)
		order := make([]string, 0, 4)
		for offset := 0; offset+ifreqSize <= int(request.length); offset += ifreqSize {
			entry := buffer[offset : offset+ifreqSize]
			name := string(bytes.TrimRight(entry[:unix.IFNAMSIZ], "\x00"))
			if name == "" {
				continue
			}
			wrapped, seen := byName[name]
			if !seen {
				flags, _ := ioctlFlags(fd, name)
				wrapped = transport.NewInterface(net.Interface{
					Name:  name,
					Index: len(order) + 1,
					MTU:   ioctlMTU(fd, name),
					Flags: flags,
				})
				byName[name] = wrapped
				order = append(order, name)
			}
			if address := sockaddrIPv4(entry); address != nil {
				mask, maskErr := ioctlAddr(fd, name, unix.SIOCGIFNETMASK)
				if maskErr != nil || len(mask) != net.IPv4len {
					mask = net.IP{255, 255, 255, 255}
				}
				wrapped.AddAddress(&net.IPNet{IP: address, Mask: net.IPMask(mask)})
			}
		}
		interfaces := make([]*transport.Interface, 0, len(order))
		for _, name := range order {
			interfaces = append(interfaces, byName[name])
		}
		if len(interfaces) == 0 {
			return nil, errors.New("SIOCGIFCONF reports no interface")
		}
		return interfaces, nil
	}
}

// sockaddrIPv4 reads the address out of one ifreq entry. The family sits at the
// start of the union, immediately after the 16-byte name.
func sockaddrIPv4(entry []byte) net.IP {
	if len(entry) < sockaddrInAddrOffset+net.IPv4len {
		return nil
	}
	if uint16(entry[unix.IFNAMSIZ])|uint16(entry[unix.IFNAMSIZ+1])<<8 != unix.AF_INET {
		return nil
	}
	return net.IPv4(entry[sockaddrInAddrOffset], entry[sockaddrInAddrOffset+1],
		entry[sockaddrInAddrOffset+2], entry[sockaddrInAddrOffset+3]).To4()
}

// ioctlFlags reads IFF_* for one interface.
func ioctlFlags(fd int, name string) (net.Flags, error) {
	if len(name) >= unix.IFNAMSIZ {
		return 0, fmt.Errorf("interface name %q is too long", name)
	}
	var request [ifreqSize]byte
	copy(request[:unix.IFNAMSIZ], name)
	if _, _, errno := unix.Syscall(unix.SYS_IOCTL, uintptr(fd), uintptr(unix.SIOCGIFFLAGS),
		uintptr(unsafe.Pointer(&request[0]))); errno != 0 {
		return 0, errno
	}
	return net.Flags(uint16(request[unix.IFNAMSIZ]) | uint16(request[unix.IFNAMSIZ+1])<<8), nil
}

// ioctlMTU reads the interface MTU; zero is acceptable when it is unknown.
func ioctlMTU(fd int, name string) int {
	if len(name) >= unix.IFNAMSIZ {
		return 0
	}
	var request [ifreqSize]byte
	copy(request[:unix.IFNAMSIZ], name)
	if _, _, errno := unix.Syscall(unix.SYS_IOCTL, uintptr(fd), uintptr(unix.SIOCGIFMTU),
		uintptr(unsafe.Pointer(&request[0]))); errno != 0 {
		return 0
	}
	return int(int32(uint32(request[unix.IFNAMSIZ]) | uint32(request[unix.IFNAMSIZ+1])<<8 |
		uint32(request[unix.IFNAMSIZ+2])<<16 | uint32(request[unix.IFNAMSIZ+3])<<24))
}

// sysfs rebuilds the interface table from /sys/class/net and an AF_INET ioctl.
func sysfs() ([]*transport.Interface, error) {
	entries, err := os.ReadDir("/sys/class/net")
	if err != nil {
		return nil, fmt.Errorf("list /sys/class/net: %w", err)
	}
	fd, err := unix.Socket(unix.AF_INET, unix.SOCK_DGRAM|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		return nil, fmt.Errorf("open ioctl socket: %w", err)
	}
	defer unix.Close(fd)
	interfaces := make([]*transport.Interface, 0, len(entries))
	for _, entry := range entries {
		name := entry.Name()
		base := "/sys/class/net/" + name
		item := net.Interface{
			Name:         name,
			Index:        readInt(base + "/ifindex"),
			MTU:          readInt(base + "/mtu"),
			Flags:        net.Flags(readInt(base + "/flags")),
			HardwareAddr: readMAC(base + "/address"),
		}
		wrapped := transport.NewInterface(item)
		for _, addr := range ipv4(base, fd, name) {
			wrapped.AddAddress(addr)
		}
		interfaces = append(interfaces, wrapped)
	}
	if len(interfaces) == 0 {
		return nil, errors.New("/sys/class/net reports no interface")
	}
	return interfaces, nil
}

// ipv4 reads one interface's IPv4 networks: the address from SIOCGIFADDR and
// the mask from SIOCGIFNETMASK. Both are plain socket ioctls, so neither needs
// the route table.
func ipv4(base string, fd int, name string) []net.Addr {
	// A dormant interface answers EADDRNOTAVAIL here; that is not an error, the
	// interface simply carries no IPv4 address to advertise.
	if readInt(base+"/flags")&unix.IFF_UP == 0 {
		return nil
	}
	address, err := ioctlAddr(fd, name, unix.SIOCGIFADDR)
	if err != nil || address == nil || address.IsUnspecified() {
		return nil
	}
	mask, maskErr := ioctlAddr(fd, name, unix.SIOCGIFNETMASK)
	if maskErr != nil || len(mask) != net.IPv4len {
		// A missing mask still yields a usable host candidate; only the derived
		// network is imprecise.
		return []net.Addr{&net.IPNet{IP: address, Mask: net.CIDRMask(32, 32)}}
	}
	return []net.Addr{&net.IPNet{IP: address, Mask: net.IPMask(mask)}}
}

// ioctlAddr reads one sockaddr_in member of struct ifreq.
func ioctlAddr(fd int, name string, request uintptr) (net.IP, error) {
	if len(name) >= unix.IFNAMSIZ {
		return nil, fmt.Errorf("interface name %q is too long", name)
	}
	var request4 [ifreqSize]byte
	copy(request4[:unix.IFNAMSIZ], name)
	if _, _, errno := unix.Syscall(unix.SYS_IOCTL, uintptr(fd), request, uintptr(unsafe.Pointer(&request4[0]))); errno != 0 {
		return nil, errno
	}
	return net.IPv4(request4[sockaddrInAddrOffset], request4[sockaddrInAddrOffset+1],
		request4[sockaddrInAddrOffset+2], request4[sockaddrInAddrOffset+3]).To4(), nil
}

// readInt reads a decimal or 0x-prefixed value from a sysfs attribute.
func readInt(path string) int {
	raw, err := os.ReadFile(path)
	if err != nil {
		return 0
	}
	value, err := strconv.ParseInt(strings.TrimSpace(string(raw)), 0, 64)
	if err != nil {
		return 0
	}
	return int(value)
}

// readMAC reads a sysfs hardware address, tolerating interfaces without one.
func readMAC(path string) net.HardwareAddr {
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil
	}
	address, err := net.ParseMAC(strings.TrimSpace(string(raw)))
	if err != nil {
		return nil
	}
	return address
}
