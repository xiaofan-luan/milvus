// Licensed to the LF AI & Data foundation under one
// or more contributor license agreements. See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership. The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License. You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

package fileresource

import (
	"context"
	"maps"

	"github.com/milvus-io/milvus-proto/go-api/v3/schemapb"
	"github.com/milvus-io/milvus/internal/util/analyzer"
	"github.com/milvus-io/milvus/pkg/v3/common"
	"github.com/milvus-io/milvus/pkg/v3/util/typeutil"
)

type textAnalyzer struct {
	params string
	names  map[string]struct{}
}

// TextMatchFiles keeps the remote analyzer definitions for one schema across retries.
type TextMatchFiles struct {
	ids       []int64
	names     map[string]struct{}
	analyzers []textAnalyzer
}

// CollectTextMatchFiles includes StructArray children and skips local analyzers.
func CollectTextMatchFiles(schema *schemapb.CollectionSchema) *TextMatchFiles {
	var files *TextMatchFiles
	for _, field := range typeutil.GetAllFieldSchemas(schema) {
		if !typeutil.IsTextMatchEnabled(field) {
			continue
		}
		value, ok := common.GetStringValue(field.GetTypeParams(), common.AnalyzerParamKey)
		if !ok {
			continue
		}
		names := AnalyzerResourceNames([]string{value})
		if len(names) == 0 {
			continue
		}
		if files == nil {
			files = &TextMatchFiles{ids: schema.GetFileResourceIds(), names: make(map[string]struct{})}
		}
		maps.Copy(files.names, names)
		files.analyzers = append(files.analyzers, textAnalyzer{params: value, names: names})
	}
	return files
}

// Acquire pins the files and checks them before a live insert can reach the writer.
func (f *TextMatchFiles) Acquire(ctx context.Context) (*Resources, error) {
	if f == nil {
		return &Resources{}, nil
	}
	manager := currentAnalyzerManager()
	if manager == nil {
		return &Resources{}, nil
	}
	res, err := manager.acquireAnalyzers(ctx, f.ids, f.names)
	if err != nil {
		return nil, err
	}
	// Use runtime options so existing fields keep their admission policy.
	for _, field := range f.analyzers {
		a, err := analyzer.NewAnalyzer(field.params, res.ExtraInfo())
		if err != nil {
			res.discardTextFiles(field.names)
			return nil, err
		}
		a.Destroy()
	}
	return res, nil
}

// A successful download may still fail to parse. Repeated ALTER preparation
// would otherwise renew the idle lease on the same bad file indefinitely.
func (r *Resources) discardTextFiles(names map[string]struct{}) {
	r.Close()
	m := r.manager
	m.mu.Lock()
	defer m.mu.Unlock()
	for _, entry := range r.entries {
		if _, used := names[entry.info.GetName()]; used && m.entries[entry.id] == entry && entry.refs == 0 && entry.workers == 0 {
			m.removeLocked(entry)
		}
	}
}
