//
// Copyright 2020 New Relic Corporation. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
//

package signal

import (
	"testing"
	"time"
)

func TestListenForWorkerSignal(t *testing.T) {
	if err := IsolateProcessGroup(); err != nil {
		t.Fatal(err)
	}

	c := ListenForWorker(1 * time.Hour)

	if err := SendReady(); err != nil {
		t.Error(err)
	}

	if state := <-c; state != WorkerReady {
		t.Error(state)
	}
}

func TestListenForWorkerTimeout(t *testing.T) {
	c := ListenForWorker(1 * time.Nanosecond)
	if state := <-c; state != WorkerTimeout {
		t.Error(state)
	}
}

// A ready signal that arrives after the timeout must not crash the
// progenitor, which is still running while it logs the timeout.
func TestListenForWorkerSignalAfterTimeout(t *testing.T) {
	if err := IsolateProcessGroup(); err != nil {
		t.Fatal(err)
	}

	c := ListenForWorker(1 * time.Nanosecond)
	if state := <-c; state != WorkerTimeout {
		t.Fatal(state)
	}
	if _, ok := <-c; ok {
		t.Fatal("state channel not closed after the timeout")
	}

	if err := SendReady(); err != nil {
		t.Fatal(err)
	}
	// Give os/signal time to relay the signal. Before the fix, it sent on
	// the closed signal channel here and panicked.
	time.Sleep(100 * time.Millisecond)
}

// A second ready signal after the first one was reported must not crash the
// progenitor either: the ready path stops relaying the signal too.
func TestListenForWorkerSecondSignalAfterReady(t *testing.T) {
	if err := IsolateProcessGroup(); err != nil {
		t.Fatal(err)
	}

	c := ListenForWorker(1 * time.Hour)
	if err := SendReady(); err != nil {
		t.Fatal(err)
	}
	if state := <-c; state != WorkerReady {
		t.Fatal(state)
	}
	if _, ok := <-c; ok {
		t.Fatal("state channel not closed after the ready signal")
	}

	if err := SendReady(); err != nil {
		t.Fatal(err)
	}
	// Give os/signal time to relay the second signal.
	time.Sleep(100 * time.Millisecond)
}

// Two listeners in one process each get the ready signal and report it
// once.
func TestListenForWorkerTwoListeners(t *testing.T) {
	if err := IsolateProcessGroup(); err != nil {
		t.Fatal(err)
	}

	first := ListenForWorker(1 * time.Hour)
	second := ListenForWorker(1 * time.Hour)
	if err := SendReady(); err != nil {
		t.Fatal(err)
	}

	for name, c := range map[string]<-chan WorkerState{"first": first, "second": second} {
		select {
		case state := <-c:
			if state != WorkerReady {
				t.Errorf("%s listener: state = %v, want ready", name, state)
			}
		case <-time.After(time.Second):
			t.Fatalf("%s listener: no state after the ready signal", name)
		}
		if _, ok := <-c; ok {
			t.Errorf("%s listener: state channel not closed", name)
		}
	}
}
