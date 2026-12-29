#include "library/searchqueryparser.h"

#include <QRegularExpression>
#include <algorithm>
#include <memory>
#include <utility>

#include "library/searchquery.h"
#include "library/trackcollection.h"
#include "track/keyutils.h"
#include "util/assert.h"

namespace {

enum class Quoted : bool {
    Incomplete,
    Complete,
};

std::pair<QString, Quoted> consumeQuotedArgument(QString argument,
        QStringList* tokens) {
    DEBUG_ASSERT(argument.startsWith("\""));

    argument = argument.mid(1);

    int quote_index = argument.indexOf("\"");
    while (quote_index == -1 && tokens->length() > 0) {
        argument += " " + tokens->takeFirst();
        quote_index = argument.indexOf("\"");
    }

    if (quote_index == -1) {
        // No ending quote found. Since we think they are going to close the
        // quote eventually, treat the entire token list as the argument for
        // now.
        return {argument, Quoted::Incomplete};
    }

    // Stuff the rest of the argument after the quote back into tokens.
    QString remaining = argument.mid(quote_index + 1).trimmed();
    if (remaining.size() != 0) {
        tokens->push_front(remaining);
    }

    if (quote_index == 0) {
        // We have found an explicit empty string ""
        // return it as "" to distinguish it from an unfinished empty string
        argument = kMissingFieldSearchTerm;
    } else {
        // Found a closing quote.
        // Slice off the quote and everything after.
        argument = argument.left(quote_index);
    }
    return {argument, Quoted::Complete};
}

/// Like in getTextArgument(), quoted strings are only recognized at the start of
/// a term or filter argument. Other quotes are literals, e.g. the inch sign in 12"
bool isOpeningQuote(const QString& query, int pos, int termPos) {
    return query[pos] == '"' &&
            (pos == termPos || query[pos - 1].isSpace() ||
                    QStringLiteral("(|-:=\"").contains(query[pos - 1]));
}

/// Returns the position of the ')' matching the '(' at openPos, ignoring quoted
/// strings. Returns -1 if there is none, or if there is no '(' at openPos.
int findClosingParenthesis(const QString& query, int openPos) {
    int parenthLevel = 0;
    for (int pos = openPos; pos < query.size(); ++pos) {
        if (query[pos] == '(') {
            parenthLevel++;
        } else if (query[pos] == ')') {
            parenthLevel--;
        } else if (isOpeningQuote(query, pos, openPos)) {
            pos = std::max(pos, static_cast<int>(query.indexOf('"', pos + 1)));
        }
        if (parenthLevel == 0) {
            return query[pos] == ')' ? pos : -1;
        }
    }
    return -1;
}

} // anonymous namespace

constexpr char kNegatePrefix[] = "-";
constexpr char kFuzzyPrefix[] = "~";

// see https://stackoverflow.com/questions/1310473/regex-matching-spaces-but-not-in-strings
#define QUOTED_STRING_LOOKAHEAD "(?=[^\"]*(\"[^\"]*\"[^\"]*)*$)"

const QRegularExpression kSplitIntoWordsRegexp = QRegularExpression(
        QStringLiteral(" " QUOTED_STRING_LOOKAHEAD));

// Matches ' OR ' (case-sensitive) or the '|' character
const QRegularExpression kSplitOnOrOperatorRegexp = QRegularExpression(
        QStringLiteral("(?:\\||\\bOR\\b)"));

SearchQueryParser::SearchQueryParser(TrackCollection* pTrackCollection, QStringList searchColumns)
        : m_pTrackCollection(pTrackCollection),
          m_searchCrates(false) {
    setSearchColumns(std::move(searchColumns));

    m_textFilters << "a" << "artist"
                  << "aa" << "album_artist"
                  << "al" << "album"
                  << "t" << "title"
                  << "g" << "genre"
                  << "cp" << "composer"
                  << "gr" << "grouping"
                  << "cm" << "comment"
                  << "lo" << "location"
                  << "dir" << "directory"
                  << "c" << "crate"
                  << "type";
    m_numericFilters << "tr" << "track"
                     << "pl" << "played"
                     << "r" << "rating"
                     << "br" << "bitrate"
                     << "id";
    m_specialFilters << "y" << "year"
                     << "k" << "key"
                     << "b" << "bpm"
                     << "du" << "duration"
                     << "ad" << "added"
                     << "dateadded"
                     << "datetime_added"
                     << "date_added";

    m_fieldToSqlColumns["a"] << "artist" << "album_artist";
    m_fieldToSqlColumns["artist"] << "artist" << "album_artist";
    m_fieldToSqlColumns["aa"] << "album_artist";
    m_fieldToSqlColumns["album_artist"] << "album_artist";
    m_fieldToSqlColumns["al"] << "album";
    m_fieldToSqlColumns["album"] << "album";
    m_fieldToSqlColumns["t"] << "title";
    m_fieldToSqlColumns["title"] << "title";
    m_fieldToSqlColumns["g"] << "genre";
    m_fieldToSqlColumns["genre"] << "genre";
    m_fieldToSqlColumns["cp"] << "composer";
    m_fieldToSqlColumns["composer"] << "composer";
    m_fieldToSqlColumns["gr"] << "grouping";
    m_fieldToSqlColumns["grouping"] << "grouping";
    m_fieldToSqlColumns["cm"] << "comment";
    m_fieldToSqlColumns["comment"] << "comment";
    m_fieldToSqlColumns["y"] << "year";
    m_fieldToSqlColumns["year"] << "year";
    m_fieldToSqlColumns["tr"] << "tracknumber";
    m_fieldToSqlColumns["track"] << "tracknumber";
    m_fieldToSqlColumns["b"] << "bpm";
    m_fieldToSqlColumns["bpm"] << "bpm";
    m_fieldToSqlColumns["br"] << "bitrate";
    m_fieldToSqlColumns["bitrate"] << "bitrate";
    m_fieldToSqlColumns["c"] << "crate";
    m_fieldToSqlColumns["crate"] << "crate";
    m_fieldToSqlColumns["du"] << "duration";
    m_fieldToSqlColumns["duration"] << "duration";
    m_fieldToSqlColumns["k"] << "key";
    m_fieldToSqlColumns["key"] << "key";
    m_fieldToSqlColumns["key_id"] << "key_id";
    m_fieldToSqlColumns["pl"] << "timesplayed";
    m_fieldToSqlColumns["played"] << "timesplayed";
    m_fieldToSqlColumns["lpl"] << "last_played_at";
    m_fieldToSqlColumns["lastplayed"] << "last_played_at";
    m_fieldToSqlColumns["r"] << "rating";
    m_fieldToSqlColumns["rating"] << "rating";
    m_fieldToSqlColumns["lo"] << "location";
    m_fieldToSqlColumns["location"] << "location";
    m_fieldToSqlColumns["dir"] << "directory";
    m_fieldToSqlColumns["directory"] << "directory";
    m_fieldToSqlColumns["type"] << "filetype";
    m_fieldToSqlColumns["ad"] << "datetime_added";
    m_fieldToSqlColumns["added"] << "datetime_added";
    m_fieldToSqlColumns["dateadded"] << "datetime_added";
    m_fieldToSqlColumns["datetime_added"] << "datetime_added";
    m_fieldToSqlColumns["id"] << "id";

    m_textFilterMatcher = QRegularExpression(QString("^-?(%1):(.*)$").arg(m_textFilters.join("|")));
    m_numericFilterMatcher = QRegularExpression(
            QString("^-?(%1):(.*)$").arg(m_numericFilters.join("|")));
    m_specialFilterMatcher = QRegularExpression(
            QString("^[~-]?(%1):(.*)$").arg(m_specialFilters.join("|")));
}

void SearchQueryParser::setSearchColumns(QStringList searchColumns) {
    m_queryColumns = std::move(searchColumns);

    // we need to create a filtered columns list that are handled differently
    for (int i = 0; i < m_queryColumns.size(); ++i) {
        if (m_queryColumns[i] == "crate") {
            m_searchCrates = true;
            m_queryColumns.removeAt(i);
            break;
        }
    }
}

SearchQueryParser::TextArgumentResult SearchQueryParser::getTextArgument(QString argument,
        QStringList* tokens,
        bool removeLeadingEqualsSign) const {
    // If the argument is empty, assume the user placed a space after an
    // advanced search command. Consume another token and treat that as the
    // argument.
    argument = argument.trimmed();
    if (argument.length() == 0) {
        if (tokens->length() > 0) {
            argument = tokens->takeFirst();
        }
    }
    StringMatch mode = StringMatch::Contains;
    if (removeLeadingEqualsSign && argument.startsWith("=")) {
        // strip the '=' from the argument
        argument = argument.mid(1);
        mode = StringMatch::Equals;
    }
    if (argument.startsWith("\"")) {
        Quoted quoted;
        std::tie(argument, quoted) = consumeQuotedArgument(argument, tokens);
        mode = quoted == Quoted::Complete && mode == StringMatch::Equals
                ? StringMatch::Equals
                : StringMatch::Contains;
    }
    return {argument, mode};
}

void SearchQueryParser::parseTokens(QStringList tokens,
                                    AndNode* pQuery) const {
    // This lambda avoids duplication in the branches for
    // 1) nested OR (invalid query or literal '(||)') and
    // 2) plain text/crate queries.
    auto createUntaggedNode = [&](const QString& arg) {
        if (m_searchCrates) {
            auto gNode = std::make_unique<OrNode>();
            gNode->addNode(std::make_unique<CrateFilterNode>(
                    &m_pTrackCollection->crates(), arg));
            gNode->addNode(std::make_unique<TextFilterNode>(
                    m_pTrackCollection->database(), m_queryColumns, arg));
            return std::unique_ptr<QueryNode>(std::move(gNode));
        }
        return std::unique_ptr<QueryNode>(std::make_unique<TextFilterNode>(
                m_pTrackCollection->database(), m_queryColumns, arg));
    };

    while (tokens.size() > 0) {
        QString token = tokens.takeFirst().trimmed();
        if (token.length() == 0) {
            continue;
        }

        // this resolves the filter shortcuts
        auto resolveFilter = [&](const QString& filter) {
            auto columns = m_fieldToSqlColumns.value(filter);
            VERIFY_OR_DEBUG_ASSERT(!columns.isEmpty()) {
                return filter;
            }
            return columns.first();
        };

        bool negate = token.startsWith(kNegatePrefix);
        std::unique_ptr<QueryNode> pNode;

        // Check for a (negated) query in parenthesis. It may span multiple tokens.
        const int openIdx = negate ? 1 : 0;
        const QString remaining = (QStringList{token} + tokens).join(' ');
        const int closingIdx = findClosingParenthesis(remaining, openIdx);

        const QRegularExpressionMatch textFilterMatch = m_textFilterMatcher.match(token);
        const QRegularExpressionMatch numericFilterMatch = m_numericFilterMatcher.match(token);
        const QRegularExpressionMatch specialFilterMatch = m_specialFilterMatcher.match(token);
        if (textFilterMatch.hasMatch()) {
            const QString field = resolveFilter(textFilterMatch.captured(1));
            // TODO/NiceToHave
            // allow 'cm:(one|two|three)
            // * check if token is '(...)'
            // * try split OR
            // * if parts > 1
            //     -> create node from each part
            //     -> wrap in OrNode
            //   else
            //     -> proceed with entire token
            //
            // alternative:
            // * check if token is '(...)'
            // * split OR
            // * prepend each part with field: cm:one|cm:two|cm:three
            auto [argument, matchMode] = getTextArgument(textFilterMatch.captured(2), &tokens);

            if (argument == kMissingFieldSearchTerm) {
                if (field == "crate") {
                    pNode = std::make_unique<NoCrateFilterNode>(
                          &m_pTrackCollection->crates());
                } else {
                    pNode = std::make_unique<NullOrEmptyTextFilterNode>(
                          m_pTrackCollection->database(), m_fieldToSqlColumns[field]);
                }
            } else if (!argument.isEmpty()) {
                if (field == "crate") {
                    pNode = std::make_unique<CrateFilterNode>(
                            &m_pTrackCollection->crates(), argument);
                } else {
                    pNode = std::make_unique<TextFilterNode>(
                            m_pTrackCollection->database(),
                            m_fieldToSqlColumns[field],
                            argument,
                            matchMode);
                }
            }
        } else if (numericFilterMatch.hasMatch()) {
            const QString field = numericFilterMatch.captured(1);
            QString argument = getTextArgument(numericFilterMatch.captured(2), &tokens).argument;

            if (!argument.isEmpty()) {
                if (argument == kMissingFieldSearchTerm) {
                    pNode = std::make_unique<NullNumericFilterNode>(
                         m_fieldToSqlColumns[field]);
                } else {
                    pNode = std::make_unique<NumericFilterNode>(
                         m_fieldToSqlColumns[field], argument);
                }
            }
        } else if (specialFilterMatch.hasMatch()) {
            bool fuzzy = token.startsWith(kFuzzyPrefix);
            bool negate = token.startsWith(kNegatePrefix);
            const QString field = resolveFilter(specialFilterMatch.captured(1));
            auto [argument, matchMode] = getTextArgument(
                    specialFilterMatch.captured(2), &tokens);

            if (!argument.isEmpty()) {
                if (field == "key") {
                    mixxx::track::io::key::ChromaticKey key =
                            KeyUtils::guessKeyFromText(argument);
                    if (key == mixxx::track::io::key::INVALID) {
                        if (argument == kMissingFieldSearchTerm) {
                            pNode = std::make_unique<NullOrEmptyTextFilterNode>(
                                    m_pTrackCollection->database(), m_fieldToSqlColumns[field]);
                        } else {
                            pNode = std::make_unique<TextFilterNode>(
                                    m_pTrackCollection->database(), m_fieldToSqlColumns[field], argument);
                        }
                    } else {
                        pNode = std::make_unique<KeyFilterNode>(key, fuzzy);
                    }
                } else if (field == "duration") {
                    pNode = std::make_unique<DurationFilterNode>(
                            m_fieldToSqlColumns[field], argument);
                } else if (field == "year") {
                    pNode = std::make_unique<YearFilterNode>(
                            m_fieldToSqlColumns[field], argument);
                } else if (field == "datetime_added") {
                    pNode = std::make_unique<DateAddedFilterNode>(argument);
                } else if (field == "bpm") {
                    if (matchMode == StringMatch::Equals) {
                        // restore = operator removed by getTextArgument()
                        argument.prepend('=');
                    }
                    pNode = std::make_unique<BpmFilterNode>(
                            argument,
                            fuzzy,
                            negate,
                            m_pTrackCollection->database());
                }
            }
        } else if (closingIdx != -1) {
            const QString nestedQuery = remaining.mid(openIdx + 1, closingIdx - openIdx - 1);
            // If there is text AFTER the ')', put it back in the tokens list
            tokens = remaining.mid(closingIdx + 1).split(' ');

            const QString trimmedNested = nestedQuery.trimmed();
            if (trimmedNested.isEmpty() ||
                    trimmedNested == QStringLiteral("OR") ||
                    trimmedNested == QStringLiteral("|") ||
                    trimmedNested == QStringLiteral("-")) {
                // Safeguard: If the parenthesis is empty or just an operator,
                // we call our lambda to treat the whole thing as a literal term.
                pNode = createUntaggedNode("(" + nestedQuery + ")");
            } else {
                pNode = parseOrNode(nestedQuery);
            }
        } else {
            // If no advanced search feature matched, treat it as a search term.
            if (negate) {
                token = token.mid(1);
            }
            // Don't trigger on a lone minus sign.
            if (!token.isEmpty()) {
                const QString argument = getTextArgument(token, &tokens).argument;
                pNode = createUntaggedNode(argument);
            }
        }
        if (pNode) {
            if (negate) {
                pNode = std::make_unique<NotNode>(std::move(pNode));
            }
            pQuery->addNode(std::move(pNode));
        }
    }
}

std::unique_ptr<AndNode> SearchQueryParser::parseAndNode(const QString& query) const {
    auto pQuery = std::make_unique<AndNode>();

    QStringList tokens = query.split(" ");
    parseTokens(std::move(tokens), pQuery.get());

    return pQuery;
}

std::unique_ptr<OrNode> SearchQueryParser::parseOrNode(const QString& query) const {
    auto pQuery = std::make_unique<OrNode>();

    const QStringList rawAndNodes = splitTopLevelOr(query);

    for (const QString& rawAndNode : rawAndNodes) {
        if (!rawAndNode.isEmpty()) {
            pQuery->addNode(parseAndNode(rawAndNode));
        }
    }

    return pQuery;
}

std::unique_ptr<QueryNode> SearchQueryParser::parseQuery(
        const QString& query,
        const QString& extraFilter) const {
    auto pQuery(std::make_unique<AndNode>());

    if (!extraFilter.isEmpty()) {
        pQuery->addNode(std::make_unique<SqlNode>(extraFilter));
    }

    if (!query.isEmpty()) {
        pQuery->addNode(parseOrNode(query));
    }

    return pQuery;
}

QStringList SearchQueryParser::splitQueryIntoWords(const QString& query) {
    QStringList queryWordList = query.split(kSplitIntoWordsRegexp,
            Qt::SkipEmptyParts);
    return queryWordList;
}

QStringList SearchQueryParser::splitTopLevelOr(const QString& query) const {
    QStringList parts;
    int lastSplitPos = 0; // start of the current segment
    int scanPos = 0;      // count of chars we've checked for quotes/parenthesis
    int termPos = 0;      // start of the current search term

    QRegularExpressionMatchIterator it = kSplitOnOrOperatorRegexp.globalMatch(query);

    while (it.hasNext()) {
        // Nth occurrence of OR/|
        QRegularExpressionMatch match = it.next();
        // position of 'O'/'|'
        int matchPos = match.capturedStart();

        // scan characters since the last match (pos after last 'R'/'|')
        // and skip quoted strings and parenthesis, if they are closed.
        while (scanPos < matchPos) {
            int closingPos = -1;
            if (isOpeningQuote(query, scanPos, termPos)) {
                closingPos = query.indexOf('"', scanPos + 1);
            } else if (scanPos == termPos ||
                    (scanPos == termPos + 1 && query[termPos] == '-')) {
                closingPos = findClosingParenthesis(query, scanPos);
            }
            if (closingPos != -1) {
                scanPos = closingPos + 1;
                termPos = scanPos;
                continue;
            }
            // Next term, unless this is the argument in 'filter: argument'
            if (query[scanPos] == ' ' && (scanPos == 0 || query[scanPos - 1] != ':')) {
                termPos = scanPos + 1;
            }
            ++scanPos;
        }

        // split if we didn't skip the operator
        if (scanPos == matchPos) {
            parts << query.mid(lastSplitPos, matchPos - lastSplitPos).trimmed();
            lastSplitPos = match.capturedEnd();
            scanPos = lastSplitPos;
            termPos = lastSplitPos;
        }
    }

    // capture the final segment
    const QString finalPart = query.mid(lastSplitPos).trimmed();
    if (!finalPart.isEmpty()) {
        parts << finalPart;
    }

    return parts;
}

bool SearchQueryParser::queryIsLessSpecific(const QString& original, const QString& changed) {
    // separate search query into tokens
    QStringList oldWordList = SearchQueryParser::splitQueryIntoWords(original);
    QStringList newWordList = SearchQueryParser::splitQueryIntoWords(changed);

    // we sort the lists for length so the comperator will pop the longest match first
    std::sort(oldWordList.begin(), oldWordList.end(), [=](const QString& v1, const QString& v2) {
        return v1.length() > v2.length();
    });
    std::sort(newWordList.begin(), newWordList.end(), [=](const QString& v1, const QString& v2) {
        return v1.length() > v2.length();
    });

    for (int i = 0; i < oldWordList.length(); i++) {
        const QString& oldWord = oldWordList.at(i);
        for (int j = 0; j < newWordList.length(); j++) {
            const QString& newWord = newWordList.at(j);
            // Note(ronso0) Look for missing '~' in newWord (fuzzy matching)?
            if ((oldWord.startsWith("-") && oldWord.startsWith(newWord)) ||
                    (!newWord.contains(":") && oldWord.contains(newWord)) ||
                    (newWord.contains(":") && oldWord.startsWith(newWord))) {
                // we found a match and can remove the search term list
                newWordList.removeAt(j);
                break;
            }
        }
    }
    // if the new search query list contains no more terms, we have a reduced
    // search term
    if (newWordList.empty()) {
        return true;
    }
    return false;
}
