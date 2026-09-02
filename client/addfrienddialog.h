#ifndef ADDFRIENDDIALOG_H
#define ADDFRIENDDIALOG_H

#include <QDialog>
#include <QGridLayout>
#include <QLineEdit>

#include "model/data.h"

using model::UserInfo;
using model::SearchHit;

//////////////////////////////////////
/// 表示一个好友搜索的结果
//////////////////////////////////////
class FriendResultItem : public QWidget {
    Q_OBJECT
public:
    // ⚠️ 这里存的是值不是引用. 原来存 const UserInfo& 指向的是 DataCenter 里的列表元素,
    //    下一次搜索会把那个列表整个换掉, 引用就悬空了.
    FriendResultItem(const SearchHit& hit);
    void clickAddBtn();

private:
    SearchHit hit;

    QPushButton* addBtn;
};

//////////////////////////////////////
/// 整个搜索好友的窗口
//////////////////////////////////////
class AddFriendDialog : public QDialog
{
    Q_OBJECT
public:
    AddFriendDialog(QWidget* parent);

    // 初始化结果显示区
    void initResultArea();

    // 往窗口中新增一个好友搜索结果
    void addResult(const SearchHit& hit);

    // 清空界面上所有的好友结果
    void clear();

    void setSearchKey(const QString& searchKey);

    void clickSearchBtn();
    void clickSearchBtnDone();

private:
    QLineEdit* searchEdit;

    // 整个窗口总的网格布局
    QGridLayout* layout;

    // 保存搜索好友的结果
    QWidget* resultContainer;
};


#endif // ADDFRIENDDIALOG_H
