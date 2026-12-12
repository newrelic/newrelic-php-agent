//
// Copyright 2026 New Relic Corporation. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
//

package main

import (
	"context"
	"errors"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/newrelic/newrelic-php-agent/daemon/internal/flatbuffersdata"
	"github.com/newrelic/newrelic-php-agent/daemon/internal/newrelic"
	"github.com/newrelic/newrelic-php-agent/daemon/internal/newrelic/collector"
)

func TestWorkerReadyWaitsForUtilizationOnlyWithAgent(t *testing.T) {
	p := newrelic.NewProcessor(newrelic.ProcessorConfig{})

	if ready := workerReady(&Config{Agent: false}, p); ready != nil {
		t.Error("a daemon not started by the agent waits before reporting ready")
	}
	if ready := workerReady(&Config{Agent: true}, p); ready != p.UtilizationReady() {
		t.Error("a daemon started by the agent doesn't wait for utilization data before reporting ready")
	}
}

// sendStub returns a send func for signalReady, and a channel that receives a
// value when it is called. The channel holds one value, so a second call
// blocks.
func sendStub() (func() error, <-chan struct{}) {
	sent := make(chan struct{}, 1)
	return func() error {
		sent <- struct{}{}
		return nil
	}, sent
}

func TestSignalReadyNilReadySendsAtOnce(t *testing.T) {
	send, sent := sendStub()

	signalReady(context.Background(), nil, send)

	select {
	case <-sent:
	default:
		t.Fatal("signalReady with a nil ready channel did not send")
	}
}

func TestSignalReadyWaitsForReady(t *testing.T) {
	send, sent := sendStub()
	ready := make(chan struct{})
	done := make(chan struct{})

	go func() {
		signalReady(context.Background(), ready, send)
		close(done)
	}()

	select {
	case <-sent:
		t.Fatal("signalReady sent before ready was closed")
	case <-time.After(50 * time.Millisecond):
	}

	close(ready)

	select {
	case <-sent:
	case <-time.After(time.Second):
		t.Fatal("signalReady did not send after ready was closed")
	}
	<-done
}

func TestSignalReadyCancelledNeverSends(t *testing.T) {
	send, sent := sendStub()
	ready := make(chan struct{})
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan struct{})

	go func() {
		signalReady(ctx, ready, send)
		close(done)
	}()

	cancel()

	select {
	case <-done:
	case <-time.After(time.Second):
		t.Fatal("signalReady did not return after ctx was cancelled")
	}

	select {
	case <-sent:
		t.Fatal("signalReady sent after ctx was cancelled")
	default:
	}
}

// testSocket returns a unix socket path for a test worker to listen on. It
// avoids t.TempDir(), whose path can exceed the unix socket path limit.
func testSocket(t *testing.T) string {
	dir, err := os.MkdirTemp("", "nrd")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { os.RemoveAll(dir) })
	return filepath.Join(dir, "nr.sock")
}

// dialWorker connects to the worker listening on sock, retrying until it
// listens.
func dialWorker(t *testing.T, sock string) net.Conn {
	for deadline := time.Now().Add(time.Second); ; {
		conn, err := net.Dial("unix", sock)
		if err == nil {
			t.Cleanup(func() { conn.Close() })
			return conn
		}
		if time.Now().After(deadline) {
			t.Fatalf("worker not listening: %v", err)
		}
		time.Sleep(5 * time.Millisecond)
	}
}

// testProcessor returns a processor whose collector calls all fail.
func testProcessor() *newrelic.Processor {
	noCollector := collector.ClientFn(func(*collector.RpmCmd, collector.RpmControls) collector.RPMResponse {
		return collector.RPMResponse{Err: errors.New("no collector in this test")}
	})
	return newrelic.NewProcessor(newrelic.ProcessorConfig{Client: noCollector})
}

// While the worker waits to report ready, it already serves agents: an
// appinfo query gets its reply before the progenitor is told.
func TestListenAndServeServesBeforeReportingReady(t *testing.T) {
	send, sent := sendStub()
	sock := testSocket(t)

	p := testProcessor()
	go p.Run()
	t.Cleanup(p.CleanExit)

	ctx, cancel := context.WithCancel(context.Background())
	t.Cleanup(cancel)
	ready := make(chan struct{})
	listenAndServe(ctx, sock, make(chan error, 1), p, true, ready, send)

	conn := dialWorker(t, sock)
	query, err := flatbuffersdata.MarshalAppInfo(&flatbuffersdata.SampleAppInfo)
	if err != nil {
		t.Fatal(err)
	}
	mw := newrelic.MessageWriter{W: conn, Type: newrelic.MessageTypeBinary}
	if _, err := mw.Write(query); err != nil {
		t.Fatal(err)
	}
	conn.SetReadDeadline(time.Now().Add(time.Second))
	if _, err := newrelic.ReadMessage(conn); err != nil {
		t.Fatalf("no appinfo reply while waiting to report ready: %v", err)
	}

	select {
	case <-sent:
		t.Fatal("reported ready before ready was closed")
	default:
	}

	close(ready)

	select {
	case <-sent:
	case <-time.After(time.Second):
		t.Fatal("not reported ready after ready was closed")
	}
}

// The ready path runWorker wires up: workerReady's channel, through
// listenAndServe. Started by the agent, the worker reports ready only once
// the processor has its utilization data; started any other way, as soon as
// it listens. The processor gathers the data only once Run starts, so the
// test holds it back by starting Run late.
func TestListenAndServeReadyFollowsUtilization(t *testing.T) {
	for _, agent := range []bool{true, false} {
		t.Run(fmt.Sprintf("agent=%v", agent), func(t *testing.T) {
			send, sent := sendStub()
			sock := testSocket(t)
			p := testProcessor()

			ctx, cancel := context.WithCancel(context.Background())
			t.Cleanup(cancel)
			listenAndServe(ctx, sock, make(chan error, 1), p, true, workerReady(&Config{Agent: agent}, p), send)
			dialWorker(t, sock)

			if !agent {
				select {
				case <-sent:
				case <-time.After(time.Second):
					t.Fatal("not reported ready after listening")
				}
				return
			}

			select {
			case <-sent:
				t.Fatal("reported ready before the processor had utilization data")
			case <-time.After(50 * time.Millisecond):
			}

			go p.Run()
			t.Cleanup(p.CleanExit)

			// Run gathers real utilization data, including a DNS lookup
			// of newrelic.com. Where DNS doesn't answer, that lasts as long
			// as the resolver's timeouts, so wait for the data itself, and
			// time only the step under test.
			select {
			case <-p.UtilizationReady():
			case <-time.After(2 * time.Minute):
				t.Fatal("no utilization data after 2m")
			}
			select {
			case <-sent:
			case <-time.After(time.Second):
				t.Fatal("not reported ready after the utilization data arrived")
			}
		})
	}
}
