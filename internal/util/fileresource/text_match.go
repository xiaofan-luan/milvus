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

	"github.com/milvus-io/milvus-proto/go-api/v3/schemapb"
	"github.com/milvus-io/milvus/internal/util/analyzer"
	"github.com/milvus-io/milvus/pkg/v3/common"
	"github.com/milvus-io/milvus/pkg/v3/util/typeutil"
)

// TextMatchParams returns only analyzers that need a remote file. Include
// StructArray children and leave local analyzers on their normal lazy path.
func TextMatchParams(schema *schemapb.CollectionSchema) []string {
	var params []string
	for _, field := range typeutil.GetAllFieldSchemas(schema) {
		if !typeutil.IsTextMatchEnabled(field) {
			continue
		}
		value, ok := common.GetStringValue(field.GetTypeParams(), common.AnalyzerParamKey)
		if ok && len(AnalyzerResourceNames([]string{value})) != 0 {
			params = append(params, value)
		}
	}
	return params
}

// AcquireTextMatch pins the schema's files for the lifetime of the native consumer.
func AcquireTextMatch(ctx context.Context, schema *schemapb.CollectionSchema) (*Resources, error) {
	params := TextMatchParams(schema)
	if len(params) == 0 || !IsPullEnabled() {
		return &Resources{}, nil
	}
	res, err := Acquire(ctx, schema.GetFileResourceIds(), params...)
	if err != nil {
		return nil, err
	}
	// Check remote files before a live insert can reach the native writer.
	// Use runtime options so existing fields keep their admission policy.
	for _, param := range params {
		a, err := analyzer.NewAnalyzer(param, res.ExtraInfo())
		if err != nil {
			res.discardTextFiles(param)
			return nil, err
		}
		a.Destroy()
	}
	return res, nil
}

// A successful download may still fail to parse. Repeated ALTER preparation
// would otherwise renew the idle lease on the same bad file indefinitely.
func (r *Resources) discardTextFiles(param string) {
	r.Close()
	m := r.manager
	if m == nil {
		return
	}
	names := AnalyzerResourceNames([]string{param})
	m.mu.Lock()
	defer m.mu.Unlock()
	for _, entry := range r.entries {
		if _, used := names[entry.info.GetName()]; used && m.entries[entry.id] == entry && entry.refs == 0 && entry.workers == 0 {
			m.removeLocked(entry)
		}
	}
}
