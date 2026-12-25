idf_component_register(SRCS "src/sound.c"
                           "src/sound_graph.c" "src/sound_graph_runner.c" "src/sound_graph_store.c"
                           "src/default_scheme_data.c"
                       INCLUDE_DIRS "include"
                       REQUIRES settings storage audio motor
                       PRIV_REQUIRES esp_system
                       EMBED_FILES "data/default_scheme.json")
