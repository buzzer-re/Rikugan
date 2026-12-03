#pragma once
// Skills as omc sees them: folders with a SKILL.md, shared by every host (Rikugan's omc agent dir: skills/<slug>/),
// and a host's own built-ins (frontmatter "host: ida" / "host: binja") in each of its databases' scratch directory
// (<scratch>/.omc/skills/<slug>/, which omc finds from the session's cwd), so the other host's chats never see them.
#include <QList>
#include <QString>
#include <QStringList>

namespace rk {

struct SkillInfo {
    QString slug;         // folder name (= frontmatter name for built-ins)
    QString description;
    QString mode;         // "plan" | "exploration" | empty
    QString host;         // "ida" | "binja": a host's own skill; empty: every host's
    bool builtin = false; // written by Rikugan (.rikugan-builtin marker)
};

// The skills a database's chats have: the shared ones and, with its scratch directory, its host's own.
QList<SkillInfo> listSkills(const QString& scratchDir = {});
// SKILL.md body without its frontmatter; empty when there is no such skill.
QString skillBody(const QString& slug, const QString& scratchDir = {});
// Every built-in slug shipped with this build (enabled or not, for any host).
QStringList builtinSkillSlugs();
// Description from the embedded copy of a built-in skill (also when it is disabled and not on disk).
QString builtinSkillDescription(const QString& slug);

}  // namespace rk
