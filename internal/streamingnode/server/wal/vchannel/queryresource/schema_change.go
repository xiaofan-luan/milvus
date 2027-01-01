package queryresource

import (
	"github.com/milvus-io/milvus/internal/streamingnode/server/wal/vchannel/growingruntime"
	"github.com/milvus-io/milvus/internal/streamingnode/server/wal/walview"
	"github.com/milvus-io/milvus/pkg/v3/streaming/util/message"
	"github.com/milvus-io/milvus/pkg/v3/util/merr"
	"github.com/milvus-io/milvus/pkg/v3/util/retry"
)

// A live ALTER can wait on a remote dictionary. The remaining events of its
// batch stay ahead of new arrivals in the bounded pending queue.
type textAlter struct {
	events  []walview.VChannelResourceEvent
	growing *growingruntime.Runtime
	change  *growingruntime.WriteSchemaChange
}

func (r *QueryRuntime) pendingTextAlter(events []walview.VChannelResourceEvent) *textAlter {
	msg := events[0].Message
	if msg == nil || msg.MessageType() != message.MessageTypeAlterCollection {
		return nil
	}
	for _, module := range r.modules {
		if growing, ok := module.(*growingruntime.Runtime); ok {
			change := growing.PendingSchemaChange(msg)
			if change != nil && change.NeedsFiles() {
				return &textAlter{events: events, growing: growing, change: change}
			}
		}
	}
	return nil
}

// No module has applied this ALTER yet. Wait for missing files outside the
// dispatcher, then return to it for ordered event application.
func (r *QueryRuntime) loadTextAlter(pending *textAlter) {
	err := retry.Handle(r.ctx, func() (bool, error) {
		if err := pending.change.Prepare(r.ctx); err != nil {
			msg := pending.events[0].Message
			return true, merr.Wrapf(err, "prepare write schema for %s at timetick %d", msg.VChannel(), msg.TimeTick())
		}
		return false, nil
	}, retry.AttemptAlways())
	if err != nil {
		return // runtime stopped
	}
	r.mu.Lock()
	if r.state == queryRuntimeClosed {
		r.mu.Unlock()
		pending.change.Close()
		return
	}
	r.resume = pending
	r.mu.Unlock()
	r.submitDrain()
}
