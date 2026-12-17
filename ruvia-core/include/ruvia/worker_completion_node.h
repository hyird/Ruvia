#pragma once

namespace ruvia {

// 16-byte intrusive completion item posted onto a worker without heap
// allocation. The caller keeps the node at a stable address until `run_`
// executes or enqueue_completion() returns false.
struct worker_completion_node {
    worker_completion_node* next_{nullptr};
    void (*run_)(worker_completion_node*){nullptr};
};

}  // namespace ruvia
