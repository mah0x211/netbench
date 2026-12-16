package main

import (
	"errors"
	"fmt"
	"net"
	"os"
	"os/signal"
	"strconv"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

const (
	defaultRecvSize = 16384
	// One largest message, header included.
	maxRecvSize = 65536
)

type serverStats struct {
	connections atomic.Uint64
	bytesIn     atomic.Uint64
	bytesOut    atomic.Uint64
}

func (stats *serverStats) print() {
	fmt.Fprintf(os.Stderr, `{"netbench_stats":1,"connections":%d,"bytes_in":%d,"bytes_out":%d}`+"\n",
		stats.connections.Load(), stats.bytesIn.Load(), stats.bytesOut.Load())
}

// connections tracks the open connections, so that the server can close
// them and wait for their handlers before it reports its statistics.
type connections struct {
	mu      sync.Mutex
	open    map[*net.TCPConn]struct{}
	closing bool
	wg      sync.WaitGroup
}

// add registers conn and reports false once the server is stopping.
func (c *connections) add(conn *net.TCPConn) bool {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.closing {
		return false
	}
	c.open[conn] = struct{}{}
	c.wg.Add(1)
	return true
}

func (c *connections) remove(conn *net.TCPConn) {
	c.mu.Lock()
	delete(c.open, conn)
	c.mu.Unlock()
	c.wg.Done()
}

// closeAll closes every open connection and waits up to timeout for their
// handlers to return.
func (c *connections) closeAll(timeout time.Duration) {
	c.mu.Lock()
	c.closing = true
	for conn := range c.open {
		conn.Close()
	}
	c.mu.Unlock()
	done := make(chan struct{})
	go func() {
		c.wg.Wait()
		close(done)
	}()
	select {
	case <-done:
	case <-time.After(timeout):
	}
}

func serveConnection(conn *net.TCPConn, recvSize int, stats *serverStats) {
	defer conn.Close()
	if err := conn.SetNoDelay(true); err != nil {
		return
	}

	// Echo every byte read: read once, at most recvSize bytes, and write all
	// of it back before the next read. TCPConn.Write writes the rest after a
	// partial write itself.
	buf := make([]byte, recvSize)
	for {
		count, err := conn.Read(buf)
		if count > 0 {
			stats.bytesIn.Add(uint64(count))
			written, werr := conn.Write(buf[:count])
			stats.bytesOut.Add(uint64(written))
			if werr != nil {
				return
			}
		}
		if err != nil {
			return
		}
	}
}

func run() int {
	var stats serverStats
	open := connections{open: make(map[*net.TCPConn]struct{})}
	if os.Getenv("NETBENCH_STATS") == "1" {
		defer stats.print()
	}
	// Runs before the statistics are printed, so that no handler still
	// counts when they are.
	defer open.closeAll(2 * time.Second)

	recvSize := defaultRecvSize
	if value := os.Getenv("NETBENCH_RECV_SIZE"); value != "" {
		size, err := strconv.ParseUint(value, 10, 31)
		if err != nil || size == 0 || size > maxRecvSize {
			fmt.Fprintf(os.Stderr, "NETBENCH_RECV_SIZE must be an integer from 1 to %d\n", maxRecvSize)
			return 2
		}
		recvSize = int(size)
	}
	port, err := strconv.ParseUint(os.Getenv("NETBENCH_PORT"), 10, 16)
	if err != nil || port == 0 {
		fmt.Fprintln(os.Stderr, "NETBENCH_PORT is required and must be an integer from 1 to 65535")
		return 2
	}
	host := os.Getenv("NETBENCH_HOST")
	if host == "" {
		host = "127.0.0.1"
	}

	signals := make(chan os.Signal, 1)
	signal.Notify(signals, os.Interrupt, syscall.SIGTERM)
	defer signal.Stop(signals)

	address := net.JoinHostPort(host, strconv.FormatUint(port, 10))
	listener, err := net.Listen("tcp", address)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		return 1
	}
	tcpListener := listener.(*net.TCPListener)
	go func() {
		<-signals
		tcpListener.Close()
	}()

	for {
		conn, err := tcpListener.AcceptTCP()
		if errors.Is(err, net.ErrClosed) {
			return 0
		}
		if err != nil {
			// Avoid a busy loop when a transient error persists.
			time.Sleep(10 * time.Millisecond)
			continue
		}
		stats.connections.Add(1)
		if !open.add(conn) {
			conn.Close()
			continue
		}
		go func() {
			defer open.remove(conn)
			serveConnection(conn, recvSize, &stats)
		}()
	}
}

func main() {
	os.Exit(run())
}
