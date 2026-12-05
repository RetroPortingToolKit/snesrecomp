"""Notify a shared content helper's host that preparation work has started."""


def report_preparation_work():
    # RunContentHelper recognizes this line; ordinary output remains in its log.
    print('[snes-content] work-started', flush=True)
