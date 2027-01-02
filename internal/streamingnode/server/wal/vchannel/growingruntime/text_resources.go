package growingruntime

import (
	"context"

	"google.golang.org/protobuf/proto"

	"github.com/milvus-io/milvus-proto/go-api/v3/schemapb"
	"github.com/milvus-io/milvus/internal/util/fileresource"
	"github.com/milvus-io/milvus/pkg/v3/util/typeutil"
)

// A write schema and all segments allocated under it share one binding. Even
// an empty segment can outlive the schema and open its writer after an ALTER.
type textResources = typeutil.SharedReference[*fileresource.Resources]

// WriteSchemaChange prepares a write schema for snapshot recovery or an ordered ALTER.
type WriteSchemaChange struct {
	schema    *schemapb.CollectionSchema
	files     *fileresource.TextMatchFiles
	resources *textResources
}

func newWriteSchemaChange(schema *schemapb.CollectionSchema) *WriteSchemaChange {
	return &WriteSchemaChange{schema: schema, files: fileresource.CollectTextMatchFiles(schema)}
}

func (s *WriteSchemaChange) NeedsFiles() bool {
	return s.files != nil
}

func (s *WriteSchemaChange) Prepare(ctx context.Context) error {
	if !s.NeedsFiles() {
		return nil
	}
	resources, err := s.files.Acquire(ctx)
	if err != nil {
		return err
	}
	if resources.ExtraInfo() != "" {
		s.resources = typeutil.NewSharedReference(resources)
	}
	return nil
}

func (s *WriteSchemaChange) Close() {
	if s != nil && s.resources != nil {
		s.resources.Close()
	}
}

// Snapshots clone the encoding schema for each segment. Legacy histories can
// have different schema bodies at the same version, so check both before reuse.
type snapshotTextResources map[int32][]*WriteSchemaChange

func (s snapshotTextResources) acquire(ctx context.Context, schema *schemapb.CollectionSchema) (*textResources, error) {
	if schema == nil {
		return nil, nil
	}
	version := schema.GetVersion()
	for _, entry := range s[version] {
		if proto.Equal(entry.schema, schema) {
			return entry.resources.Clone(), nil
		}
	}
	entry := newWriteSchemaChange(schema)
	if err := entry.Prepare(ctx); err != nil || entry.resources == nil {
		return nil, err
	}
	s[version] = append(s[version], entry)
	return entry.resources.Clone(), nil
}

func (s snapshotTextResources) close() {
	for _, entries := range s {
		for _, entry := range entries {
			entry.Close()
		}
	}
}
