//
// Copyright 2026 New Relic Corporation. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
//

package main

import (
	"context"
	"errors"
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

// While the worker waits to report ready, it already serves agents: an
// appinfo query gets its reply before the progenitor is told.
func TestListenAndServeServesBeforeReportingReady(t *testing.T) {
	send, sent := sendStub()

	// Not t.TempDir(): its path can exceed the unix socket path limit.
	dir, err := os.MkdirTemp("", "nrd")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { os.RemoveAll(dir) })
	sock := filepath.Join(dir, "nr.sock")

	noCollector := collector.ClientFn(func(*collector.RpmCmd, collector.RpmControls) collector.RPMResponse {
		return collector.RPMResponse{Err: errors.New("no collector in this test")}
	})
	p := newrelic.NewProcessor(newrelic.ProcessorConfig{Client: noCollector})
	go p.Run()
	t.Cleanup(p.CleanExit)

	ctx, cancel := context.WithCancel(context.Background())
	t.Cleanup(cancel)
	ready := make(chan struct{})
	listenAndServe(ctx, sock, make(chan error, 1), p, true, ready, send)

	var conn net.Conn
	for deadline := time.Now().Add(time.Second); ; {
		if conn, err = net.Dial("unix", sock); err == nil {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("worker not listening: %v", err)
		}
		time.Sleep(5 * time.Millisecond)
	}
	defer conn.Close()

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
