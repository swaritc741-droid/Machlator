package com.K1rAQu.Machlator

import java.util.Locale

/**
 * Steam's own list of download regions, with names a player can read. Android-free (PC test:
 * tests/test_library/run_store_logic_test.py).
 *
 * Where the list comes from: the description (appinfo) of app 7, the Steam client itself, holds "client_cell_list":
 * each download region (cell id) with a "loc_name" such as "de_frankfurt", "ru_moscow", "us_seattle" or "iceland" -
 * the list the desktop client's "Download region" setting shows (libsteamclient reads the same key: "GetCellList - no
 * client_cell_list in appinfo yet"). 0.2.18 showed bare cell numbers with server host names instead.
 */
object SteamRegions {
    class Region(val cell: Int, val token: String) {
        /** "Germany – Frankfurt", "Россия – Moscow", "Iceland". */
        fun name(russian: Boolean): String = display(token, russian)

    /** The same in the language [lang] ("en", "ru", "uk", "zh-CN"). */
        fun nameIn(lang: String): String = display(token, lang)
    }

    /** Reads "client_cell_list" out of app 7's description as text (VDF). Empty when it is not there. */
    fun parse(appInfoText: String): List<Region> {
        val at = appInfoText.indexOf("\"client_cell_list\"")
        if (at < 0) return emptyList()
        val open = appInfoText.indexOf('{', at)
        if (open < 0) return emptyList()
        // The block ends where its braces balance.
        var depth = 0
        var end = appInfoText.length
        for (i in open until appInfoText.length) {
            when (appInfoText[i]) {
                '{' -> depth++
                '}' -> { depth--; if (depth == 0) { end = i; break } }
            }
        }
        val block = appInfoText.substring(open, end)
        val entry = Regex("\"(\\d+)\"\\s*\\{[^{}]*?\"loc_name\"\\s*\"([^\"]+)\"[^{}]*\\}")
        return entry.findAll(block).mapNotNull { m ->
            val cell = m.groupValues[1].toIntOrNull() ?: return@mapNotNull null
            if (cell <= 0) null else Region(cell, m.groupValues[2].trim().lowercase())
        }.distinctBy { it.cell }.toList()
    }

    /** Kept in the settings as "cell:token;cell:token". */
    fun encode(list: List<Region>): String = list.joinToString(";") { "${it.cell}:${it.token}" }

    fun decode(s: String): List<Region> = s.split(';').mapNotNull { e ->
        val c = e.substringBefore(':').toIntOrNull() ?: return@mapNotNull null
        val t = e.substringAfter(':', "")
        if (c <= 0 || t.isEmpty()) null else Region(c, t)
    }

    /** The list as the picker shows it: by name, the cell the logon gave marked by the caller. */
    fun sorted(list: List<Region>, russian: Boolean): List<Region> = sortedIn(list, if (russian) "ru" else "en")

    fun sortedIn(list: List<Region>, lang: String): List<Region> =
        list.sortedWith(compareBy({ it.nameIn(lang).lowercase(locale(lang)) }, { it.cell }))

    private fun locale(lang: String): Locale = when (lang) {
        "ru", "uk" -> Locale.forLanguageTag(lang)
        "zh-CN" -> Locale.SIMPLIFIED_CHINESE
        else -> Locale.ENGLISH
    }

    // Country codes in the tokens that are not ISO 3166 ones, or tokens whose country Valve wrote wrongly.
    private val COUNTRY_FIX = mapOf("uk" to "GB", "ua_dubai" to "AE", "in_jakarta" to "ID")

    // Tokens that name a country (or an area) without a city.
    private val WHOLE = mapOf(
        "iceland" to "IS", "israel" to "IL", "singapore" to "SG", "cambodia" to "KH", "vietnam" to "VN", "belgium" to "BE",
        "switzerland" to "CH", "luxembourg" to "LU", "panama" to "PA", "puerto_rico" to "PR", "kazakhstan" to "KZ",
        "mongolia" to "MN", "venezuela" to "VE", "ecuador" to "EC", "bolivia" to "BO", "belarus" to "BY", "portugal" to "PT",
        "bulgaria" to "BG", "croatia" to "HR", "lithuania" to "LT", "kuwait" to "KW", "maritius" to "MU", "mauritius" to "MU",
        "reunion" to "RE", "guam" to "GU", "tw_taiwan" to "TW")

    // English, Russian, Ukrainian.
    private val AREAS = mapOf(
        "caucasus" to Triple("Caucasus", "Кавказ", "Кавказ"),
        "central_asia" to Triple("Central Asia", "Центральная Азия", "Центральна Азія"),
        "pacific_islands" to Triple("Pacific Islands", "Острова Тихого океана", "Острови Тихого океану"),
        "canary_islands" to Triple("Spain – Canary Islands", "Испания – Канарские острова", "Іспанія – Канарські острови"))

    // Simplified Chinese.
    private val AREAS_ZH = mapOf(
        "caucasus" to "高加索地区", "central_asia" to "中亚",
        "pacific_islands" to "太平洋群岛", "canary_islands" to "西班牙 – 加那利群岛")

    private val CITY = mapOf(
        "newyork" to "New York", "sanjose" to "San Jose", "sao_paulo" to "São Paulo", "hongkong" to "Hong Kong",
        "la" to "Los Angeles", "dc" to "Washington, D.C.", "kualalumpur" to "Kuala Lumpur", "sandiego" to "San Diego",
        "stlouis" to "St. Louis", "mexicocity" to "Mexico City", "buenosaires" to "Buenos Aires", "capetown" to "Cape Town",
        "stpetersburg" to "St. Petersburg", "portoalegre" to "Porto Alegre", "rio" to "Rio de Janeiro",
        "belohorizonte" to "Belo Horizonte", "campogrande" to "Campo Grande", "xian" to "Xi'an", "goteborg" to "Göteborg",
        "kiev" to "Kyiv", "dusseldorf" to "Düsseldorf", "malmo" to "Malmö", "zurich" to "Zürich")

    private val CITY_ZH = mapOf(
        "adelaide" to "阿德莱德", "almaty" to "阿拉木图", "amsterdam" to "阿姆斯特丹", "anchorage" to "安克雷奇",
        "ankara" to "安卡拉", "athens" to "雅典", "atlanta" to "亚特兰大", "auckland" to "奥克兰",
        "austin" to "奥斯汀", "baguio" to "碧瑶", "bangalore" to "班加罗尔", "bangkok" to "曼谷",
        "barcelona" to "巴塞罗那", "beijing" to "北京", "belem" to "贝伦", "belohorizonte" to "贝洛奥里藏特",
        "berlin" to "柏林", "bogota" to "波哥大", "boston" to "波士顿", "brasilia" to "巴西利亚",
        "brisbane" to "布里斯班", "bucharest" to "布加勒斯特", "budapest" to "布达佩斯", "buenosaires" to "布宜诺斯艾利斯",
        "busan" to "釜山", "cairo" to "开罗", "calgary" to "卡尔加里", "campogrande" to "大坎普",
        "capetown" to "开普敦", "cebu" to "宿务", "changsha" to "长沙", "charlotte" to "夏洛特",
        "chengdu" to "成都", "chennai" to "金奈", "chicago" to "芝加哥", "chongqing" to "重庆",
        "columbus" to "哥伦布", "copenhagen" to "哥本哈根", "cuiaba" to "库亚巴", "curitiba" to "库里蒂巴",
        "dalian" to "大连", "dallas" to "达拉斯", "davao" to "达沃", "dc" to "华盛顿特区",
        "delhi" to "新德里", "denver" to "丹佛", "detroit" to "底特律", "dongguan" to "东莞",
        "dubai" to "迪拜", "dublin" to "都柏林", "dusseldorf" to "杜塞尔多夫", "edmonton" to "埃德蒙顿",
        "frankfurt" to "法兰克福", "fukuoka" to "福冈", "goteborg" to "哥德堡", "guangzhou" to "广州",
        "hamburg" to "汉堡", "hangzhou" to "杭州", "harbin" to "哈尔滨", "helsinki" to "赫尔辛基",
        "hongkong" to "香港", "honolulu" to "檀香山", "houston" to "休斯敦", "hyderabad" to "海得拉巴",
        "irkutsk" to "伊尔库茨克", "istanbul" to "伊斯坦布尔", "izmir" to "伊兹密尔", "jakarta" to "雅加达",
        "johannesburg" to "约翰内斯堡", "karachi" to "卡拉奇", "katowice" to "卡托维兹", "kazan" to "喀山",
        "kharkiv" to "哈尔科夫", "kiev" to "基辅", "kolkata" to "加尔各答", "kualalumpur" to "吉隆坡",
        "kunming" to "昆明", "la" to "洛杉矶", "lagos" to "拉各斯", "lima" to "利马",
        "london" to "伦敦", "lviv" to "利沃夫", "madrid" to "马德里", "malaga" to "马拉加",
        "malmo" to "马尔默", "manaus" to "马瑙斯", "manchester" to "曼彻斯特", "manila" to "马尼拉",
        "marseille" to "马赛", "melbourne" to "墨尔本", "mexicocity" to "墨西哥城", "miami" to "迈阿密",
        "milan" to "米兰", "minneapolis" to "明尼阿波利斯", "montreal" to "蒙特利尔", "moscow" to "莫斯科",
        "mumbai" to "孟买", "munich" to "慕尼黑", "nagoya" to "名古屋", "nairobi" to "内罗毕",
        "nanjing" to "南京", "nanning" to "南宁", "newyork" to "纽约", "ningbo" to "宁波",
        "novosibirsk" to "新西伯利亚", "odessa" to "敖德萨", "osaka" to "大阪", "oslo" to "奥斯陆",
        "ottawa" to "渥太华", "paris" to "巴黎", "perth" to "珀斯", "philadelphia" to "费城",
        "phoenix" to "凤凰城", "pittsburgh" to "匹兹堡", "portoalegre" to "阿雷格里港", "prague" to "布拉格",
        "qingdao" to "青岛", "rabat" to "拉巴特", "recife" to "累西腓", "riga" to "里加",
        "rio" to "里约热内卢", "riyadh" to "利雅得", "rome" to "罗马", "rostov" to "顿河畔罗斯托夫",
        "sacramento" to "萨克拉门托", "salvador" to "萨尔瓦多", "sandiego" to "圣迭戈", "sanjose" to "圣何塞",
        "santiago" to "圣地亚哥", "sao_paulo" to "圣保罗", "sapporo" to "札幌", "seattle" to "西雅图",
        "sendai" to "仙台", "seoul" to "首尔", "sevastopol" to "塞瓦斯托波尔", "shanghai" to "上海",
        "shenyang" to "沈阳", "shenzhen" to "深圳", "stlouis" to "圣路易斯", "stockholm" to "斯德哥尔摩",
        "stpetersburg" to "圣彼得堡", "suzhou" to "苏州", "sydney" to "悉尼", "taiwan" to "台湾",
        "tianjin" to "天津", "tokyo" to "东京", "toronto" to "多伦多", "urumqi" to "乌鲁木齐",
        "valencia" to "瓦伦西亚", "vancouver" to "温哥华", "vienna" to "维也纳", "vladivostok" to "符拉迪沃斯托克",
        "warsaw" to "华沙", "winnipeg" to "温尼伯", "wuhan" to "武汉", "xian" to "西安",
        "yekaterinburg" to "叶卡捷琳堡", "zhengzhou" to "郑州", "zurich" to "苏黎世")

    private fun country(code: String, lang: String): String {
        if (lang == "zh-CN") {
            if (code == "US") return "美国"
            if (code == "GB") return "英国"
        }
        if (code == "US") return if (lang == "en") "US" else "США"
        if (code == "GB") return when (lang) { "ru" -> "Великобритания"; "uk" -> "Велика Британія"; else -> "UK" }
        // A code that is not a well-formed region ("XX1") has no name: it shows as it is.
        val name = runCatching { Locale.Builder().setRegion(code).build().getDisplayCountry(locale(lang)) }
            .getOrDefault("")
        return if (name.isEmpty() || name == code) code else name
    }

    private fun titled(s: String) = s.split('_').filter { it.isNotEmpty() }
        .joinToString(" ") { w -> w.replaceFirstChar { it.uppercaseChar() } }

    fun display(token: String, russian: Boolean): String = display(token, if (russian) "ru" else "en")

    fun display(token: String, lang: String): String {
        if (lang == "zh-CN") AREAS_ZH[token]?.let { return it }
        AREAS[token]?.let { return when (lang) { "ru" -> it.second; "uk" -> it.third; else -> it.first } }
        WHOLE[token]?.let { return country(it, lang) }
        val m = Regex("^([a-z]{2})_(.+)$").find(token) ?: return titled(token)
        val code = COUNTRY_FIX[token] ?: COUNTRY_FIX[m.groupValues[1]] ?: m.groupValues[1].uppercase()
        val city = if (lang == "zh-CN") CITY_ZH[m.groupValues[2]] ?: titled(m.groupValues[2])
            else CITY[m.groupValues[2]] ?: titled(m.groupValues[2])
        return "${country(code, lang)} – $city"
    }
}
