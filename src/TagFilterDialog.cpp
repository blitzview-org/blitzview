#include "TagFilterDialog.h"

#include "TagSymbols.h"

#include <QCheckBox>
#include <QCursor>
#include <QDialogButtonBox>
#include <QFrame>
#include <QLabel>
#include <QListWidget>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QStyle>
#include <QVBoxLayout>

TagFilterDialog::TagFilterDialog(const QStringList& tags,
                                 const QStringList& activeTags,
                                 QWidget* parent)
    : QDialog(parent)
{
    setWindowTitle(tr("Filter by Tag"));

    auto* layout = new QVBoxLayout(this);

    // Every widget exists from the start, the empty/non-empty state only
    // toggles visibility: a live refresh (setTags) can turn "No tags found."
    // into a list while the dialog is open
    m_empty = new QLabel(tr("No tags found."), this);
    layout->addWidget(m_empty);
    m_prompt = new QLabel(tr("Show items with any of the checked tags:"), this);
    layout->addWidget(m_prompt);

    m_selectAll = new QCheckBox(tr("Select &all"), this);
    layout->addWidget(m_selectAll);

    m_list = new QListWidget(this);
    layout->addWidget(m_list);

    // Clicking the label text toggles the checkbox too, not just the
    // indicator box. A click ON the indicator already toggled the state
    // via QListWidget's built-in handling before this signal fires — do
    // not toggle again there, or the click would cancel itself out.
    // The row layout is indicator → icon → text: the icon region lies
    // past labelStart and intentionally counts as label (toggles).
    connect(m_list, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
        const QRect r = m_list->visualItemRect(item);
        const int clickX = m_list->viewport()->mapFromGlobal(QCursor::pos()).x();
        const int indicatorWidth = m_list->style()->pixelMetric(
            QStyle::PM_IndicatorWidth, nullptr, m_list);
        const int spacing = m_list->style()->pixelMetric(
            QStyle::PM_CheckBoxLabelSpacing, nullptr, m_list);
        const int labelStart = r.left() + indicatorWidth + spacing;
        if (clickX >= labelStart)
            item->setCheckState(item->checkState() == Qt::Checked
                                   ? Qt::Unchecked : Qt::Checked);
    });

    // Master checkbox instead of a button: it also SHOWS the state
    // (all / some / none), which a button cannot, and one control covers
    // both directions. A button whose label flips between "Check all" and
    // "Uncheck all" changes under the cursor, which reads as a glitch.
    m_selectAll->setTristate(true);
    connect(m_selectAll, &QCheckBox::clicked, this, [this]() {
        // Qt cycles a tristate box Unchecked → Partially → Checked on
        // click, but "partially" is not a command. So the target is
        // derived from the LIST — anything less than all checked means
        // "check everything" — and the box is corrected afterwards.
        int checkable = 0;
        // Separate statements on purpose: the operands of `<` have no
        // guaranteed evaluation order, so `checkable` must be filled in
        // before it is read.
        const int checked = countChecked(&checkable);
        const Qt::CheckState target = (checked < checkable)
            ? Qt::Checked : Qt::Unchecked;
        for (int i = 0; i < m_list->count(); ++i) {
            QListWidgetItem* item = m_list->item(i);
            // Skip the group rule: setting a check state on it would
            // give the separator row a checkbox of its own
            if (item->flags() & Qt::ItemIsUserCheckable)
                item->setCheckState(target);
        }
        syncSelectAll();
    });
    connect(m_list, &QListWidget::itemChanged,
            this, [this]() { syncSelectAll(); });

    // Shown while the scope's metadata is still being read: the list may
    // grow, and a tag the user expects may simply not have arrived yet
    m_pending = new QLabel(this);
    m_pending->setWordWrap(true);
    m_pending->setEnabled(false);   // secondary, greyed text
    m_pending->hide();
    layout->addWidget(m_pending);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);

    populate(tags, activeTags);
    resize(340, qMin(480, 160 + int(tags.size()) * 24));
}

void TagFilterDialog::populate(const QStringList& tags, const QStringList& checked)
{
    // Tags carrying a symbol first, the rest after a rule — same split as
    // the Tags settings page, so the two lists read alike
    QStringList availableTags = tags;
    const int split = TagSymbols::partitionBySymbol(availableTags);

    // Rebuilding must not count as user edits: one syncSelectAll at the end
    const QSignalBlocker block(m_list);
    m_list->clear();
    const int iconPx = style()->pixelMetric(QStyle::PM_SmallIconSize,
                                            nullptr, m_list);
    for (int i = 0; i < availableTags.size(); ++i) {
        if (i == split && split > 0) {
            // Inert row carrying a QFrame rule. No checkable flag, so
            // checkedTags() cannot pick it up.
            auto* sep = new QListWidgetItem(m_list);
            sep->setFlags(Qt::NoItemFlags);
            sep->setSizeHint(QSize(0, 9));
            auto* rule = new QFrame(m_list);
            rule->setFrameShape(QFrame::HLine);
            rule->setFrameShadow(QFrame::Sunken);
            m_list->setItemWidget(sep, rule);
        }
        const QString& tag = availableTags.at(i);
        auto* item = new QListWidgetItem(tag, m_list);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(checked.contains(tag) ? Qt::Checked : Qt::Unchecked);
        // Tag symbol — same visual as the grid badges; blank for the
        // tags below the rule, which show no badge either
        item->setIcon(TagSymbols::iconFor(tag, iconPx));
    }

    const bool empty = availableTags.isEmpty();
    m_empty->setVisible(empty);
    m_prompt->setVisible(!empty);
    m_selectAll->setVisible(!empty);
    m_list->setVisible(!empty);
    syncSelectAll();
}

void TagFilterDialog::setTags(const QStringList& tags)
{
    const QStringList checked = checkedTags();
    // Checked tags stay offered even if no file in scope carries them
    // (MediaModel::tagsInDirectory adds the active criterion the same way)
    QStringList offered = tags;
    for (const QString& t : checked)
        if (!offered.contains(t))
            offered.append(t);
    offered.sort(Qt::CaseInsensitive);

    QStringList current;
    for (int i = 0; i < m_list->count(); ++i)
        if (m_list->item(i)->flags() & Qt::ItemIsUserCheckable)
            current.append(m_list->item(i)->text());
    QStringList sortedCurrent = current;
    sortedCurrent.sort(Qt::CaseInsensitive);
    if (sortedCurrent == offered)
        return;   // nothing new — leave the list (and the user) alone

    const QString currentTag = m_list->currentItem() ? m_list->currentItem()->text()
                                                     : QString();
    const int scroll = m_list->verticalScrollBar()->value();
    populate(offered, checked);
    for (int i = 0; i < m_list->count(); ++i) {
        if (!currentTag.isEmpty() && m_list->item(i)->text() == currentTag) {
            m_list->setCurrentRow(i, QItemSelectionModel::NoUpdate);
            break;
        }
    }
    m_list->verticalScrollBar()->setValue(scroll);

    // Grow with the list up to the initial cap, never shrink under the user
    const int wanted = qMin(480, 160 + int(offered.size()) * 24);
    if (height() < wanted)
        resize(width(), wanted);
}

void TagFilterDialog::setMetadataProgress(int done, int total)
{
    if (total <= 0) {
        m_pending->hide();
        return;
    }
    m_pending->setText(tr("Reading metadata… %1 of %2 files — more tags may appear.")
                           .arg(done).arg(total));
    m_pending->show();
}

int TagFilterDialog::countChecked(int* checkable) const
{
    int checked = 0;
    if (checkable)
        *checkable = 0;
    for (int i = 0; i < m_list->count(); ++i) {
        const QListWidgetItem* item = m_list->item(i);
        // The group rule is not a row the user can check
        if (!(item->flags() & Qt::ItemIsUserCheckable))
            continue;
        if (checkable)
            ++*checkable;
        if (item->checkState() == Qt::Checked)
            ++checked;
    }
    return checked;
}

void TagFilterDialog::syncSelectAll()
{
    if (!m_selectAll || !m_list)
        return;
    int checkable = 0;
    const int checked = countChecked(&checkable);
    // setCheckState emits stateChanged/toggled, NOT clicked — the handler
    // above is bound to clicked(), so this cannot loop back into itself.
    m_selectAll->setCheckState(checked == 0                        ? Qt::Unchecked
                               : checked == checkable              ? Qt::Checked
                                                                   : Qt::PartiallyChecked);
}

QStringList TagFilterDialog::checkedTags() const
{
    QStringList out;
    if (!m_list)
        return out;
    for (int i = 0; i < m_list->count(); ++i) {
        const QListWidgetItem* item = m_list->item(i);
        if ((item->flags() & Qt::ItemIsUserCheckable)
            && item->checkState() == Qt::Checked)
            out.append(item->text());
    }
    return out;
}
