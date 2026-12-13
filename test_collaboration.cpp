#include "collaboration.hpp"
#include <cassert>
#include <iostream>

int main() {
    CollaborationGraph graph;
    graph.add({"implement", "implement renderer", {}, {}, CollaborationGraph::State::ready, {"interface.v1"}, {}, {"patch"}});
    graph.add({"docs", "write independent docs"});
    assert(graph.task("implement").state == CollaborationGraph::State::waiting_for_event);
    auto work = graph.claim_ready("agent-1");
    assert(work && work->id == "docs"); // blocked worker does other useful work
    graph.transition("docs", CollaborationGraph::State::done);
    assert(!graph.claim_ready("agent-1"));

    graph.publish({"interface.v1", "architect", "decision", "immutable view state", {}, 0, .9});
    assert(graph.task("implement").state == CollaborationGraph::State::ready);
    work = graph.claim_ready("agent-2");
    assert(work && work->id == "implement" && work->owner == "agent-2");

    graph.wait_for("implement", {"review.v1"});
    assert(graph.task("implement").state == CollaborationGraph::State::waiting_for_event);
    assert(graph.task("implement").owner.empty());
    graph.publish({"review.v1", "reviewer", "finding", "approved"});
    assert(graph.task("implement").state == CollaborationGraph::State::ready);

    graph.publish({"interface.v1", "architect", "decision", "immutable view state v2", "interface.v1"});
    assert(graph.artifact("interface.v1")->version == 2);
    std::cout << "collaboration tests passed\n";
}
