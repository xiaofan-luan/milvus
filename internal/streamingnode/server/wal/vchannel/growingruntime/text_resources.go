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

func prepareTextResources(ctx context.Context, schema *schemapb.CollectionSchema) (*textResources, error) {
	resources, err := fileresource.AcquireTextMatch(ctx, schema)
	if err != nil {
		return nil, err
	}
	if resources.ExtraInfo() == "" {
		resources.Close()
		return nil, nil
	}
	return typeutil.NewSharedReference(resources), nil
}

// WriteSchemaChange holds a schema and its files until the ordered ALTER takes ownership.
type WriteSchemaChange struct {
	schema    *schemapb.CollectionSchema
	resources *textResources
}

func (s *WriteSchemaChange) NeedsFiles() bool {
	return len(fileresource.TextMatchParams(s.schema)) > 0
}

func (s *WriteSchemaChange) Prepare(ctx context.Context) error {
	var err error
	s.resources, err = prepareTextResources(ctx, s.schema)
	return err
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
			return cloneTextResources(entry.resources), nil
		}
	}
	resources, err := prepareTextResources(ctx, schema)
	if err != nil || resources == nil {
		return nil, err
	}
	s[version] = append(s[version], &WriteSchemaChange{schema: schema, resources: resources})
	return cloneTextResources(resources), nil
}

func cloneTextResources(resources *textResources) *textResources {
	if resources == nil {
		return nil
	}
	return resources.Clone()
}

func (s snapshotTextResources) close() {
	for _, entries := range s {
		for _, entry := range entries {
			entry.Close()
		}
	}
}
