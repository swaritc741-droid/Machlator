package com.K1rAQu.Machlator

/**
 * Which games the library shows and in what order. Kept free of Android so the PC test
 * (tests/test_library/run_launcher_logic_test.py) checks it.
 */
object LibraryOrder {
    enum class Sort(val id: String) { RECENT("recent"), NAME("name"), SIZE("size") }
    enum class Source(val id: String) { STEAM("steam"), GOG("gog"), EPIC("epic"), FILES("files") }

    const val ALL = "all"
    const val SUPPORTED = "supported"

    /** [size]: bytes on the disk, 0 = not known. [played]: when it was last started (ms), 0 = never. */
    class Item(val id: String, val name: String, val source: Source, val supported: Boolean, val size: Long, val played: Long)

    fun sort(id: String?): Sort = Sort.entries.firstOrNull { it.id == id } ?: Sort.RECENT

    /** [installedBy]: who put the files here ("steam", "gog", "epic", "dmg", ""); [store]: the store whose marks the game's files carry. */
    fun source(installedBy: String, store: String): Source =
        Source.entries.firstOrNull { it != Source.FILES && it.id == installedBy }
            ?: listOf(Source.STEAM, Source.GOG, Source.EPIC).firstOrNull { store.startsWith(it.id, ignoreCase = true) }
            ?: Source.FILES

    /** The filters worth offering: only those that leave something out and something in; none for fewer than two games. */
    fun filters(items: List<Item>): List<String> {
        if (items.size < 2) return emptyList()
        val out = arrayListOf(ALL)
        if (items.any { it.supported } && items.any { !it.supported }) out += SUPPORTED
        val sources = Source.entries.filter { s -> items.any { it.source == s } }
        if (sources.size > 1) out += sources.map { it.id }
        return out
    }

    fun passes(name: String, query: String): Boolean = name.contains(query.trim(), ignoreCase = true)

    fun pick(items: List<Item>, filter: String, query: String, sort: Sort): List<Item> {
        val shown = items.filter { i ->
            passes(i.name, query) && when (filter) {
                ALL -> true
                SUPPORTED -> i.supported
                else -> i.source.id == filter
            }
        }
        val byName = compareBy<Item> { it.name.lowercase() }
        return when (sort) {
            Sort.NAME -> shown.sortedWith(byName)
            Sort.SIZE -> shown.sortedWith(compareByDescending<Item> { it.size }.then(byName))
            Sort.RECENT -> shown.sortedWith(compareByDescending<Item> { it.played }.then(byName))
        }
    }

    /** The game of the large card: the one last started; before any start, the one last opened, else the first by name. */
    fun hero(items: List<Item>, lastOpened: String?): Item? =
        items.filter { it.played > 0 }.maxByOrNull { it.played }
            ?: items.firstOrNull { it.id == lastOpened }
            ?: items.minByOrNull { it.name.lowercase() }
}