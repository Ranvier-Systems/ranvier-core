#!/usr/bin/env python3
"""Unit tests for prompt_loader: what is sent, and replaying whole conversations.

Pure-Python, no cluster needed.
Run: python3 -m pytest tests/integration/test_prompt_loader.py -v
"""

import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import pytest  # noqa: E402

from prompt_loader import PromptLoader, user_turns  # noqa: E402


def _chat(n, turns):
    """Conversation n with that many user turns, each answered."""
    messages = [{"role": "system", "content": f"system {n}"}]
    for t in range(turns):
        messages += [{"role": "user", "content": f"question {n}.{t}"},
                     {"role": "assistant", "content": f"answer {n}.{t}"}]
    return messages


@pytest.fixture
def chats(tmp_path):
    path = tmp_path / "chats.jsonl"
    path.write_text("\n".join(json.dumps({"messages": _chat(n, 1 + n % 3)}) for n in range(12)) + "\n"
                    + json.dumps({"messages": [{"role": "assistant", "content": "nobody asked"}]}) + "\n")
    return str(path)


def _loader(path, **kwargs):
    loader = PromptLoader(**kwargs)
    loader.load_file(path)
    return loader


def _order(loader, count=12):
    return [loader.next_conversation()[0] for _ in range(count)]


def test_a_turn_holds_the_history_and_ends_with_the_user():
    turns = user_turns(_chat(1, 3))
    assert [len(t) for t in turns] == [2, 4, 6]
    assert all(t[-1]["role"] == "user" for t in turns)
    assert turns[2][:4] == turns[1]  # each turn extends the one before


def test_replay_sends_every_turn_of_every_conversation_once(chats):
    loader = _loader(chats, sampling="replay", seed=1)
    sent = [loader.next_conversation() for _ in range(12)]
    assert not loader.replay_wrapped
    assert len({conversation for conversation, _ in sent}) == 12
    assert sum(len(turns) for _, turns in sent) == 24
    loader.next_conversation()
    assert loader.replay_wrapped


def test_replay_order_depends_only_on_the_seed(chats):
    first = _order(_loader(chats, sampling="replay", seed=1))
    assert first == _order(_loader(chats, sampling="replay", seed=1))
    assert first != _order(_loader(chats, sampling="replay", seed=2))


def test_the_warm_up_starts_from_the_other_end(chats):
    main = _order(_loader(chats, sampling="replay", seed=1))
    warm_up = _order(_loader(chats, sampling="replay", seed=1, reverse_replay=True))
    assert warm_up == main[::-1]


@pytest.mark.parametrize("sampling", ["random", "sequential", "weighted"])
def test_single_prompts_end_with_the_user(chats, sampling):
    loader = _loader(chats, sampling=sampling, seed=3)
    prompts = [loader.get_prompt() for _ in range(30)]
    assert all(messages[-1]["role"] == "user" for messages, _, _ in prompts)


def test_sequential_keeps_the_files_order(chats):
    loader = _loader(chats, sampling="sequential", seed=3, shared_prefix_ratio=0.9)
    assert [loader.get_prompt()[0][0]["content"] for _ in range(12)] == [f"system {n}" for n in range(12)]


def test_a_line_without_a_user_message_is_reported(chats):
    stats = _loader(chats).get_stats()
    assert stats.total_failed == 1
    assert "No user message" in stats.errors[0]


if __name__ == "__main__":
    sys.exit(pytest.main([__file__, "-v"]))
