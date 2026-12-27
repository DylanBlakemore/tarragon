def can_build(env, platform):
    # The owner process is an editor-build feature. The module still configures on
    # other targets so that register_types compiles to nothing.
    return True


def configure(env):
    pass


def get_doc_classes():
    return ["TarragonBake", "TarragonFilm", "TarragonGym", "TarragonPlay", "TarragonPlayCamera", "TarragonPlayDriver"]


def get_doc_path():
    return "doc_classes"
