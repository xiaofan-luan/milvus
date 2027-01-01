package growingruntime

import (
	"context"

	"github.com/milvus-io/milvus/internal/streamingnode/server/wal/walview"
	"github.com/milvus-io/milvus/pkg/v3/mlog"
	"github.com/milvus-io/milvus/pkg/v3/streaming/util/message"
	"github.com/milvus-io/milvus/pkg/v3/streaming/util/message/messageutil"
)

// ApplyLiveEvent applies an ordered event during catchup or live drain. On error,
// its owner must discard unpublished resources or panic for a serving runtime;
// the event may have already changed some of its segments.
func (r *Runtime) ApplyLiveEvent(ctx context.Context, event walview.VChannelResourceEvent) error {
	if r == nil {
		return nil
	}
	change := r.PendingSchemaChange(event.Message)
	if change != nil {
		if err := change.Prepare(ctx); err != nil {
			return err
		}
		defer change.Close()
	}
	return r.ApplyPreparedEvent(ctx, event, change)
}

// PendingSchemaChange skips events already covered by the snapshot.
func (r *Runtime) PendingSchemaChange(msg message.ImmutableMessage) *WriteSchemaChange {
	if msg == nil || msg.MessageType() != message.MessageTypeAlterCollection || msg.TimeTick() <= r.growingWatermark.Current() {
		return nil
	}
	altered := message.MustAsImmutableAlterCollectionMessageV2(msg)
	if !messageutil.IsSchemaChange(altered.Header()) {
		return nil
	}
	return &WriteSchemaChange{schema: altered.MustBody().GetUpdates().GetSchema()}
}

// ApplyPreparedEvent installs the prepared binding at the ALTER's WAL position.
func (r *Runtime) ApplyPreparedEvent(ctx context.Context, event walview.VChannelResourceEvent, next *WriteSchemaChange) error {
	r.eventMu.Lock()
	defer r.eventMu.Unlock()
	for r.refresh != nil && r.refresh.err == nil && len(r.refresh.pending) >= 1024 {
		r.eventCond.Wait()
	}
	if stage := r.refresh; stage != nil && stage.err == nil && stage.includes(event) {
		stage.pending = append(stage.pending, event)
	}
	if event.QueryBarrier != nil {
		r.markTimeTicks(event.QueryBarrier.TimeTick, event.QueryBarrier.TimeTick)
		return nil
	}
	if event.Message != nil {
		return r.applyMessage(ctx, event.Message, next)
	}
	if event.SegmentSealed != nil {
		r.markSegmentSealed(event.SegmentSealed.SegmentID, event.SegmentSealed.SealedAtDataVersion)
	}
	return nil
}

func (r *Runtime) applyMessage(ctx context.Context, msg message.ImmutableMessage, next *WriteSchemaChange) error {
	if r == nil || msg == nil {
		return nil
	}
	timeTick := msg.TimeTick()
	applyGrowing := timeTick > r.growingWatermark.Current()
	applyTransform := messageAdvancesTransformFrontier(msg) && timeTick > r.transformWatermark.Current()
	if next != nil && applyGrowing {
		if err := r.collection.UpdateSchema(next.schema, timeTick); err != nil {
			return err
		}
		// The shared collection may already be ahead during partition replay.
		// Each replay still advances its own allocation schema and pins together.
		r.mu.Lock()
		old := r.writeResources
		r.writeSchema, r.writeResources = next.schema, next.resources
		next.resources = nil
		r.mu.Unlock()
		if old != nil {
			old.Close()
		}
	} else if err := r.dispatchMessage(ctx, msg, applyGrowing, applyTransform); err != nil {
		return err
	}
	var transform uint64
	if applyTransform {
		transform = timeTick
	}
	r.markTimeTicks(timeTick, transform)
	mlog.Debug(ctx, "applied live message to growing runtime",
		mlog.FieldVChannel(msg.VChannel()),
		mlog.String("messageType", msg.MessageType().String()),
		mlog.Uint64("timeTick", timeTick),
		mlog.Bool("applyGrowing", applyGrowing),
		mlog.Bool("applyTransform", applyTransform),
		mlog.Uint64("appliedGrowingTimeTick", r.growingWatermark.Current()),
		mlog.Uint64("appliedTransformTimeTick", r.transformWatermark.Current()),
	)
	return nil
}

func messageAdvancesTransformFrontier(msg message.ImmutableMessage) bool {
	return messageutil.ClassifyTransformLogMessage(msg) != messageutil.TransformLogKindNone
}
