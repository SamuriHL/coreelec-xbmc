/*
 *  Copyright (C) 2013-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DirectoryProvider.h"

#include "ContextMenuManager.h"
#include "FileItem.h"
#include "ServiceBroker.h"
#include "addons/AddonEvents.h"
#include "addons/AddonManager.h"
#include "addons/RepositoryUpdater.h"
#include "favourites/FavouritesService.h"
#include "filesystem/Directory.h"
#include "interfaces/AnnouncementManager.h"
#include "interfaces/IAnnouncer.h"
#include "jobs/JobManager.h"
#include "music/MusicFileItemClassify.h"
#include "music/MusicThumbLoader.h"
#include "pictures/PictureThumbLoader.h"
#include "pvr/PVRManager.h"
#include "pvr/PVRThumbLoader.h"
#include "resources/LocalizeStrings.h"
#include "resources/ResourcesComponent.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/ExecString.h"
#include "utils/PlayerUtils.h"
#include "utils/SortUtils.h"
#include "utils/StringUtils.h"
#include "utils/URIUtils.h"
#include "utils/Variant.h"
#include "utils/XMLUtils.h"
#include "utils/guilib/GUIBuiltinsUtils.h"
#include "utils/guilib/GUIContentUtils.h"
#include "utils/log.h"
#include "video/VideoFileItemClassify.h"
#include "video/VideoInfoTag.h"
#include "video/VideoThumbLoader.h"
#include "video/guilib/VideoGUIUtils.h"
#include "video/guilib/VideoPlayActionProcessor.h"
#include "video/guilib/VideoSelectActionProcessor.h"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <memory>
#include <mutex>
#include <utility>

// LOCK ORDER RULE FOR THIS FILE
//
// Never acquire the GfxContext lock while holding m_section.
//
// The GUI thread takes them in the order GfxContext -> m_section:
// CGUIWindowManager::PreviousWindow() locks the GfxContext (guilib/GUIWindowManager.cpp)
// and holds it across the window close animation, ActivateWindow() and AllocResources(),
// which reaches CGUIBaseContainer::UpdateListProvider() -> Fetch() -> m_section.
//
// So any thread that takes the two in the opposite order deadlocks the whole GUI. Two
// ways into the GfxContext from here, both of which used to run under m_section:
//   * destroying or freeing a CGUIStaticItem - ~CGUIListItem -> CGUIListItemLayout::
//     FreeResources -> CGUITexture::FreeResources -> CGUITextureManager::ReleaseTexture,
//     which locks the GfxContext (guilib/TextureManager.cpp);
//   * evaluating a CGUIInfoLabel/InfoBool - CGUIInfoManager -> GUIINFO::GetWindow ->
//     CGUIWindowManager::GetWindow, which locks the GfxContext.
// Both are reachable off the GUI thread: OnJobComplete() runs on a CJobManager worker and
// OnTimeout() on the CTimer thread. Observed as a permanent GUI hang on stopping playback
// (main thread in PreviousWindow -> Fetch, job worker in OnJobComplete -> ReleaseTexture).
//
// Therefore: evaluate info labels before taking m_section, and hand items that are about
// to die to a local that outlives the lock scope. OnJobComplete() and OnTimeout() must not take
// the GfxContext at all, as the destructor waits for them, on a thread that may hold it.
// The info-label members (m_url, m_target, m_sortMethod, m_sortOrder, m_limit, m_browse) are
// written only by the constructors, so reading them without the lock is safe.

using namespace XFILE;
using namespace KODI;
using namespace KODI::MESSAGING;
using namespace KODI::UTILS::GUILIB;
using namespace PVR;

class CDirectoryProvider::CSubscriber : public ANNOUNCEMENT::IAnnouncer
{
public:
  explicit CSubscriber(ISubscriberCallback& invalidate) : m_callback(invalidate)
  {
    CServiceBroker::GetAnnouncementManager()->AddAnnouncer(
        this, ANNOUNCEMENT::VideoLibrary | ANNOUNCEMENT::AudioLibrary | ANNOUNCEMENT::Player |
                  ANNOUNCEMENT::GUI);
  }
  ~CSubscriber() override { CServiceBroker::GetAnnouncementManager()->RemoveAnnouncer(this); }

  virtual bool IsReadyToUse() const { return true; }

protected:
  bool OnEventPublished(Topic topic = Topic::UNSPECIFIED)
  {
    return m_callback.OnEventPublished(topic);
  }

private:
  CSubscriber() = delete;

  // IAnnouncer implementation
  void Announce(ANNOUNCEMENT::AnnouncementFlag flag,
                const std::string& sender,
                const std::string& message,
                const CVariant& data) override
  {
    if (flag & ANNOUNCEMENT::VideoLibrary && OnEventPublished(Topic::VIDEO_LIBRARY))
      return;

    if (flag & ANNOUNCEMENT::AudioLibrary && OnEventPublished(Topic::AUDIO_LIBRARY))
      return;

    if (flag & ANNOUNCEMENT::Player)
    {
      if (message == "OnPlay" || message == "OnResume" || message == "OnStop")
        OnEventPublished(Topic::PLAYER);
    }
    else
    {
      // if we're in a database transaction, don't bother doing anything just yet
      if (data.isMember("transaction") && data["transaction"].asBoolean())
        return;

      // if there was a database update, we set the update state
      // to PENDING to fire off a new job in the next update
      if (message == "OnScanFinished" || message == "OnCleanFinished" || message == "OnUpdate" ||
          message == "OnRemove" || message == "OnRefresh")
        OnEventPublished();
    }
  }

  CCriticalSection m_critSection;
  ISubscriberCallback& m_callback;
};

namespace
{
class CAddonsSubscriber : public CDirectoryProvider::CSubscriber
{
public:
  explicit CAddonsSubscriber(ISubscriberCallback& invalidate)
    : CDirectoryProvider::CSubscriber(invalidate)
  {
    CServiceBroker::GetAddonMgr().Events().Subscribe(
        this,
        [this](const ADDON::AddonEvent& event)
        {
          if (typeid(event) == typeid(ADDON::AddonEvents::Enabled) ||
              typeid(event) == typeid(ADDON::AddonEvents::Disabled) ||
              typeid(event) == typeid(ADDON::AddonEvents::ReInstalled) ||
              typeid(event) == typeid(ADDON::AddonEvents::UnInstalled) ||
              typeid(event) == typeid(ADDON::AddonEvents::MetadataChanged) ||
              typeid(event) == typeid(ADDON::AddonEvents::AutoUpdateStateChanged))
          {
            OnEventPublished();
          }
        });

    CServiceBroker::GetRepositoryUpdater().Events().Subscribe(
        this, [this](const ADDON::CRepositoryUpdater::RepositoryUpdated& /*event*/)
        { OnEventPublished(); });
  }
  ~CAddonsSubscriber() override
  {
    CServiceBroker::GetRepositoryUpdater().Events().Unsubscribe(this);
    CServiceBroker::GetAddonMgr().Events().Unsubscribe(this);
  }
};

class CPVRSubscriber : public CDirectoryProvider::CSubscriber
{
public:
  explicit CPVRSubscriber(ISubscriberCallback& invalidate)
    : CDirectoryProvider::CSubscriber(invalidate)
  {
    CServiceBroker::GetPVRManager().Events().Subscribe(
        this,
        [this](const PVR::PVREvent& event)
        {
          if (event == PVR::PVREvent::ManagerStarted)
            m_pvrStarted.test_and_set();
          else if (event == PVR::PVREvent::ManagerStarting ||
                   event == PVR::PVREvent::ManagerStopping ||
                   event == PVR::PVREvent::ManagerStopped)
            m_pvrStarted.clear();

          if (!m_pvrStarted.test())
            return;

          using enum PVR::PVREvent;
          if (event == ManagerStarted || event == ManagerStopped ||
              event == RecordingsInvalidated || event == TimersInvalidated ||
              event == ChannelGroupsInvalidated || event == SavedSearchesInvalidated ||
              event == ClientsInvalidated || event == ClientsPrioritiesInvalidated)
          {
            OnEventPublished();
          }
        });

    if (CServiceBroker::GetPVRManager().IsStarted())
      m_pvrStarted.test_and_set();
  }
  ~CPVRSubscriber() override { CServiceBroker::GetPVRManager().Events().Unsubscribe(this); }

  bool IsReadyToUse() const override { return m_pvrStarted.test(); }

private:
  std::atomic_flag m_pvrStarted{};
};

class CFavouritesSubscriber : public CDirectoryProvider::CSubscriber
{
public:
  explicit CFavouritesSubscriber(ISubscriberCallback& invalidate)
    : CDirectoryProvider::CSubscriber(invalidate)
  {
    CServiceBroker::GetFavouritesService().Events().Subscribe(
        this,
        [this](const CFavouritesService::FavouritesUpdated& /*event*/) { OnEventPublished(); });
  }
  ~CFavouritesSubscriber() override
  {
    CServiceBroker::GetFavouritesService().Events().Unsubscribe(this);
  }
};

std::unique_ptr<CDirectoryProvider::CSubscriber> GetSubscriber(const std::string& url,
                                                               ISubscriberCallback& invalidate)
{
  if (URIUtils::IsProtocol(url, "addons"))
    return std::make_unique<CAddonsSubscriber>(invalidate);
  else if (URIUtils::IsProtocol(url, "pvr"))
    return std::make_unique<CPVRSubscriber>(invalidate);
  else if (URIUtils::IsProtocol(url, "favourites"))
    return std::make_unique<CFavouritesSubscriber>(invalidate);
  else
    return std::make_unique<CDirectoryProvider::CSubscriber>(invalidate);
}

class CDirectoryJob : public CJob
{
public:
  CDirectoryJob(const std::string& url,
                const std::string& target,
                SortDescription sort,
                int limit,
                CDirectoryProvider::BrowseMode browse,
                int parentID)
    : m_url(url),
      m_targetKey(target),
      m_target(target),
      m_sort(sort),
      m_limit(limit),
      m_browse(browse),
      m_parentID(parentID)
  {
  }
  ~CDirectoryJob() override = default;

  const char* GetType() const override { return "directory"; }
  bool Equals(const CJob* job) const override
  {
    if (strcmp(job->GetType(), GetType()) == 0)
    {
      const auto* dirJob = dynamic_cast<const CDirectoryJob*>(job);
      if (dirJob && dirJob->m_url == m_url && dirJob->m_targetKey == m_targetKey &&
          dirJob->m_sort.sortBy == m_sort.sortBy && dirJob->m_sort.sortOrder == m_sort.sortOrder &&
          dirJob->m_sort.sortAttributes == m_sort.sortAttributes &&
          dirJob->m_sort.limitStart == m_sort.limitStart &&
          dirJob->m_sort.limitEnd == m_sort.limitEnd && dirJob->m_limit == m_limit &&
          dirJob->m_browse == m_browse && dirJob->m_parentID == m_parentID)
        return true;
    }
    return false;
  }

  bool DoWork() override
  {
    CFileItemList items;
    if (CDirectory::GetDirectory(m_url, items, "", DIR_FLAG_DEFAULTS))
    {
      // sort the items if necessary
      if (m_sort.sortBy != SortBy::NONE)
        items.Sort(m_sort);

      // limit must not exceed the number of items
      int limit = (m_limit == 0) ? items.Size() : std::min(static_cast<int>(m_limit), items.Size());
      if (limit < items.Size())
        m_items.reserve(limit + 1);
      else
        m_items.reserve(limit);

      for (int i = 0; i < limit; i++)
      {
        auto item{std::make_shared<CGUIStaticItem>(*items[i])};
        if (item->HasProperty("node.visible"))
          item->SetVisibleCondition(item->GetProperty("node.visible").asString(), m_parentID);

        GetThumbLoader(item)->LoadItem(item.get());

        m_items.emplace_back(std::move(item));
      }

      if (items.HasProperty("node.target"))
        m_target = items.GetProperty("node.target").asString();

      if ((m_browse == CDirectoryProvider::BrowseMode::ALWAYS && !items.IsEmpty()) ||
          (m_browse == CDirectoryProvider::BrowseMode::AUTO && limit < items.Size()))
      {
        // Add a special item to the end of the list, which can be used to open the
        // full listing containing all items in the given target window.
        if (!m_target.empty())
        {
          CFileItem item(m_url, true);
          item.SetLabel(
              CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(22082)); // More...
          item.SetArt("icon", "DefaultFolder.png");
          item.SetProperty("node.target", m_target);
          item.SetProperty("node.type", "target_folder"); // make item identifiable, e.g. by skins

          m_items.emplace_back(std::make_shared<CGUIStaticItem>(item));
        }
        else
          CLog::LogF(LOGWARNING, "Cannot add 'More...' item to list. No target window given.");
      }
    }
    return true;
  }

  std::shared_ptr<CThumbLoader> GetThumbLoader(const std::shared_ptr<CGUIStaticItem>& item)
  {
    using enum InfoTagType;

    if (VIDEO::IsVideo(*item))
    {
      InitThumbLoader<CVideoThumbLoader>(VIDEO);
      return m_thumbloaders[InfoTagType::VIDEO];
    }
    if (MUSIC::IsAudio(*item))
    {
      InitThumbLoader<CMusicThumbLoader>(AUDIO);
      return m_thumbloaders[InfoTagType::AUDIO];
    }
    if (item->IsPicture())
    {
      InitThumbLoader<CPictureThumbLoader>(PICTURE);
      return m_thumbloaders[InfoTagType::PICTURE];
    }
    if (item->IsPVRChannelGroup())
    {
      InitThumbLoader<CPVRThumbLoader>(PVR);
      return m_thumbloaders[PVR];
    }
    InitThumbLoader<CProgramThumbLoader>(PROGRAM);
    return m_thumbloaders[PROGRAM];
  }

  template<class CThumbLoaderClass>
  void InitThumbLoader(InfoTagType type)
  {
    if (!m_thumbloaders.contains(type))
    {
      auto thumbLoader{std::make_shared<CThumbLoaderClass>()};
      thumbLoader->OnLoaderStart();
      m_thumbloaders.insert({type, std::move(thumbLoader)});
    }
  }

  const std::vector<CGUIStaticItemPtr>& GetItems() const { return m_items; }
  std::vector<CGUIStaticItemPtr> TakeItems() { return std::move(m_items); }
  const std::string& GetTarget() const { return m_target; }
  std::vector<InfoTagType> GetItemTypes(std::vector<InfoTagType>& itemTypes) const
  {
    itemTypes.clear();
    for (const auto& [type, _] : m_thumbloaders)
      itemTypes.emplace_back(type);
    return itemTypes;
  }

private:
  std::string m_url;
  std::string m_targetKey;
  std::string m_target;
  SortDescription m_sort;
  unsigned int m_limit{10};
  CDirectoryProvider::BrowseMode m_browse{CDirectoryProvider::BrowseMode::AUTO};
  int m_parentID;
  std::vector<CGUIStaticItemPtr> m_items;
  std::map<InfoTagType, std::shared_ptr<CThumbLoader>> m_thumbloaders;
};
} // unnamed namespace

CDirectoryProvider::CDirectoryProvider(const TiXmlElement* element, int parentID)
  : IListProvider(parentID),
    m_nextJobTimer(this)
{
  assert(element);
  if (!element->NoChildren())
  {
    const char* target = element->Attribute("target");
    if (target)
      m_target.SetLabel(target, "", parentID);

    const char* sortMethod = element->Attribute("sortby");
    if (sortMethod)
      m_sortMethod.SetLabel(sortMethod, "", parentID);

    const char* sortOrder = element->Attribute("sortorder");
    if (sortOrder)
      m_sortOrder.SetLabel(sortOrder, "", parentID);

    const char* limit = element->Attribute("limit");
    if (limit)
      m_limit.SetLabel(limit, "", parentID);

    const char* browse = element->Attribute("browse");
    if (browse)
      m_browse.SetLabel(browse, "", parentID);

    m_url.SetLabel(element->FirstChild()->ValueStr(), "", parentID);
  }
}

CDirectoryProvider::CDirectoryProvider(const CDirectoryProvider& other)
  : IListProvider(other),
    m_updateState(UpdateState::INVALIDATED),
    m_nextJobTimer(this),
    m_url(other.m_url),
    m_target(other.m_target),
    m_sortMethod(other.m_sortMethod),
    m_sortOrder(other.m_sortOrder),
    m_limit(other.m_limit),
    m_browse(other.m_browse),
    m_currentUrl(other.m_currentUrl),
    m_currentTarget(other.m_currentTarget),
    m_currentSort(other.m_currentSort),
    m_currentLimit(other.m_currentLimit),
    m_currentBrowse(other.m_currentBrowse)
{
}

CDirectoryProvider::~CDirectoryProvider()
{
  Reset();

  // Reset() waits neither for a completion nor for a timeout that is already running. Neither
  // takes the GfxContext, which this thread may hold, and neither starts anything after Reset().
  if (const auto jobManager = CServiceBroker::GetJobManager())
    jobManager->RemoveCallback(this);
  m_nextJobTimer.Stop(true);
}

std::unique_ptr<IListProvider> CDirectoryProvider::Clone()
{
  return std::make_unique<CDirectoryProvider>(*this);
}

void CDirectoryProvider::StartDirectoryJob()
{
  // Called with m_section held, also on the job worker and on the timer thread.
  m_jobPending = false;
  m_lastJobStartedAt = std::chrono::system_clock::now();
  m_nextJobTimer.Stop();

  CLog::Log(LOGDEBUG, "CDirectoryProvider[{}]: refreshing...", m_currentUrl);
  m_jobID = CServiceBroker::GetJobManager()->AddJob(
      new CDirectoryJob(m_currentUrl, m_nextJobTarget, m_currentSort, m_currentLimit,
                        m_currentBrowse, GetParentId()),
      this);
}

bool CDirectoryProvider::Update(bool forceRefresh)
{
  // we never need to force refresh here
  bool changed = false;
  bool fireJob = false;

  // update the URL & limit and fire off a new job if needed
  fireJob |= UpdateURL();
  fireJob |= UpdateSort();
  fireJob |= UpdateLimit();
  fireJob |= UpdateBrowse();
  fireJob &= !m_currentUrl.empty();

  // Evaluated before m_section is taken - see the lock order rule at the top of this file.
  const std::string target{m_target.GetLabel(GetParentId(), false)};

  // Destroyed after m_section is released - see the lock order rule at the top of this file.
  std::vector<CGUIStaticItemPtr> oldItems;
  // Snapshot taken under m_section; visibility is evaluated after it is released, because
  // InfoBool::Get() reaches the GfxContext - see the lock order rule at the top of this file.
  std::vector<CGUIStaticItemPtr> items;

  {
    std::unique_lock lock(m_section);
    oldItems.swap(m_replacedItems);

    // A job started outside Update() got the target of the last call. Refresh again if that was
    // outdated; the items there are stay valid, so they are shown meanwhile.
    const bool targetChanged =
        m_delayedJobStarted && target != m_nextJobTarget && !m_currentUrl.empty();
    m_delayedJobStarted = false;
    m_nextJobTarget = target;

    if (m_updateState == UpdateState::INVALIDATED)
      fireJob = true;
    else if (m_updateState == UpdateState::DONE)
      changed = true;

    m_updateState = UpdateState::OK;

    if (fireJob)
    {
      if (m_jobID)
      {
        // Ignore update request for now.
        // We will start another update job once the currently running has finished.
        m_jobPending = true;
        changed = false;
      }
      else
      {
        if (m_jobPending)
        {
          // Ignore the update request.
          // We already have scheduled another update job.
          changed = false;
        }
        else
        {
          // Start a new update job.
          StartDirectoryJob();
        }
      }
    }
    else if (targetChanged)
    {
      if (m_jobID)
        m_jobPending = true;
      else if (!m_jobPending)
        StartDirectoryJob();
    }

    if (!changed)
      items = m_items;
  }

  oldItems.clear(); // GUI teardown, outside m_section

  for (const auto& i : items)
    changed |= i->UpdateVisibility(GetParentId());

  return changed; //! @todo Also returned changed if properties are changed (if so, need to update scroll to letter).
}

void CDirectoryProvider::Fetch(std::vector<std::shared_ptr<CGUIListItem>>& items)
{
  std::vector<std::shared_ptr<CGUIListItem>> fetched;
  {
    std::unique_lock lock(m_section);
    for (const auto& i : m_items)
    {
      if (i->IsVisible())
        fetched.push_back(i);
    }
  }
  // swap rather than clear-and-fill under the lock: the caller's previous items may hold the
  // last reference, and destroying them reaches the texture manager - see the lock order rule
  // at the top of this file. The old contents die with `fetched`, after m_section is released.
  items.swap(fetched);
}

void CDirectoryProvider::Reset()
{
  // Destroyed after m_section is released - see the lock order rule at the top of this file.
  std::vector<CGUIStaticItemPtr> oldItems;
  std::vector<CGUIStaticItemPtr> replacedItems;
  {
    std::unique_lock lock(m_section);
    if (m_jobID)
      CServiceBroker::GetJobManager()->CancelJob(m_jobID);
    m_jobID = 0;
    m_jobPending = false;
    m_delayedJobStarted = false;
    m_lastJobStartedAt = {};
    m_nextJobTimer.Stop();
    oldItems.swap(m_items);
    replacedItems.swap(m_replacedItems);
    m_currentTarget.clear();
    m_currentUrl.clear();
    m_itemTypes.clear();
    m_currentSort.sortBy = SortBy::NONE;
    m_currentSort.sortOrder = SortOrder::ASCENDING;
    m_currentLimit = 0;
    m_currentBrowse = BrowseMode::AUTO;
    m_updateState = UpdateState::OK;
  }

  oldItems.clear(); // GUI teardown, outside m_section
  replacedItems.clear();

  {
    std::unique_lock subscriptionLock(m_subscriptionSection);
    m_subscriber.reset();
  }
}

void CDirectoryProvider::FreeResources(bool immediately)
{
  std::vector<CGUIStaticItemPtr> items;
  std::vector<CGUIStaticItemPtr> replacedItems;
  {
    std::unique_lock lock(m_section);
    items = m_items;
    replacedItems.swap(m_replacedItems);
  }
  // FreeMemory() reaches CGUITextureManager::ReleaseTexture and therefore the GfxContext -
  // see the lock order rule at the top of this file.
  for (const auto& item : items)
    item->FreeMemory(immediately);
}

void CDirectoryProvider::OnJobComplete(unsigned int jobID, bool success, CJob* job)
{
  // This runs on a CJobManager worker, and the destructor waits for it: it must not take the
  // GfxContext, not even outside m_section. So the previous items are left for the GUI thread
  // to destroy, and a follow-up job gets the target that Update() evaluated.
  std::unique_lock lock(m_section);

  // Cancelled when it was past cancelling: not ours any more
  if (jobID != m_jobID)
    return;

  if (success)
  {
    std::ranges::move(m_items, std::back_inserter(m_replacedItems));
    m_items.clear();

    if (job->GetPendingCallbackCount() > 1)
    {
      // Deep copy items since other callbacks will also receive this job's results,
      // and each container needs independent visibility state and layout
      const auto& sourceItems = static_cast<CDirectoryJob*>(job)->GetItems();
      m_items.reserve(sourceItems.size());
      for (const auto& item : sourceItems)
        m_items.emplace_back(std::make_shared<CGUIStaticItem>(*item));
    }
    else
    {
      // the worker destroys the job, which must not be the last to hold the items
      m_items = static_cast<CDirectoryJob*>(job)->TakeItems();
    }

    m_currentTarget = static_cast<CDirectoryJob*>(job)->GetTarget();
    static_cast<CDirectoryJob*>(job)->GetItemTypes(m_itemTypes);
    if (m_updateState == UpdateState::OK)
      m_updateState = UpdateState::DONE;
  }
  m_jobID = 0;

  if (m_jobPending)
  {
    // Handle delayed update request(s).

    using namespace std::chrono_literals;
    static constexpr auto JOB_RATE_LIMIT = 1s;
    const auto now{std::chrono::system_clock::now()};
    const auto nextJobAllowedAt{m_lastJobStartedAt + JOB_RATE_LIMIT};

    // Start a new update job now if the timeslice of the finished one is over, else delayed. The
    // timer refuses 0 ms, and to start while its last callback is still ending: the pending
    // request would then block every later one.
    if (now >= nextJobAllowedAt ||
        !m_nextJobTimer.Start(
            std::chrono::duration_cast<std::chrono::milliseconds>(nextJobAllowedAt - now)))
    {
      StartDirectoryJob();
      m_delayedJobStarted = true;
    }
  }
}

void CDirectoryProvider::OnTimeout()
{
  // On the timer thread, and the destructor waits for it: must not take the GfxContext either.
  std::unique_lock lock(m_section);
  if (m_jobPending)
  {
    StartDirectoryJob();
    m_delayedJobStarted = true;
  }
}

bool CDirectoryProvider::OnEventPublished(Topic topic /*= Topic::UNSPECIFIED*/)
{
  std::unique_lock lock(m_section);
  switch (topic)
  {
    case Topic::UNSPECIFIED:
      // Always invalidate.
      break;
    case Topic::PLAYER:
      // We don't need to do anything if there is no matching sort method.
      if (m_currentSort.sortBy != SortBy::NONE && m_currentSort.sortBy != SortBy::LAST_PLAYED &&
          m_currentSort.sortBy != SortBy::DATE_ADDED && m_currentSort.sortBy != SortBy::PLAYCOUNT &&
          m_currentSort.sortBy != SortBy::LAST_USED)
        return false;
      break;
    case Topic::VIDEO_LIBRARY:
      // We don't need to do anything if there are no fitting items.
      return std::ranges::find(m_itemTypes, InfoTagType::VIDEO) == m_itemTypes.cend();
    case Topic::AUDIO_LIBRARY:
      // We don't need to do anything if there are no fitting items.
      return std::ranges::find(m_itemTypes, InfoTagType::AUDIO) == m_itemTypes.cend();
  }
  m_updateState = UpdateState::INVALIDATED;
  return true;
}

std::string CDirectoryProvider::GetTarget(const CFileItem& item) const
{
  std::string target = item.GetProperty("node.target").asString();

  if (target.empty())
  {
    std::unique_lock lock(m_section);
    target = m_currentTarget;
  }
  // Evaluated outside m_section - see the lock order rule at the top of this file.
  if (target.empty())
    target = m_target.GetLabel(GetParentId(), false);

  return target;
}

bool CDirectoryProvider::OnClick(const std::shared_ptr<CGUIListItem>& item)
{
  std::shared_ptr<CFileItem> targetItem{std::static_pointer_cast<CFileItem>(item)};

  if (targetItem->IsFavourite())
  {
    targetItem = CServiceBroker::GetFavouritesService().ResolveFavourite(*targetItem);
    if (!targetItem)
      return false;
  }

  const CExecString exec{*targetItem, GetTarget(*targetItem)};
  const bool isPlayMedia{exec.GetFunction() == "playmedia"};

  // video select action setting is for files only, except exec func is playmedia...
  if (targetItem->HasVideoInfoTag() && (!targetItem->IsFolder() || isPlayMedia))
  {
    const std::string targetWindow{GetTarget(*targetItem)};
    if (!targetWindow.empty())
      targetItem->SetProperty("targetwindow", targetWindow);

    KODI::VIDEO::GUILIB::CVideoSelectActionProcessor proc{targetItem};
    if (proc.ProcessDefaultAction())
      return true;
  }

  // exec the execute string for the original (!) item
  CFileItem fileItem{*std::static_pointer_cast<CFileItem>(item)};

  if (fileItem.HasProperty("node.target_url"))
    fileItem.SetPath(fileItem.GetProperty("node.target_url").asString());

  return CGUIBuiltinsUtils::ExecuteAction({fileItem, GetTarget(fileItem)}, targetItem);
}

bool CDirectoryProvider::OnPlay(const std::shared_ptr<CGUIListItem>& item)
{
  std::shared_ptr<CFileItem> targetItem{std::static_pointer_cast<CFileItem>(item)};

  if (targetItem->IsFavourite())
  {
    targetItem = CServiceBroker::GetFavouritesService().ResolveFavourite(*targetItem);
    if (!targetItem)
      return false;
  }

  // video play action setting is for files and folders...
  if (targetItem->HasVideoInfoTag() ||
      (targetItem->IsFolder() && VIDEO::UTILS::IsItemPlayable(*targetItem)))
  {
    KODI::VIDEO::GUILIB::CVideoPlayActionProcessor proc{targetItem};
    if (proc.ProcessDefaultAction())
      return true;
  }

  if (CPlayerUtils::IsItemPlayable(*targetItem))
  {
    const CExecString exec{*targetItem, GetTarget(*targetItem)};
    if (exec.GetFunction() == "playmedia")
    {
      // exec as is
      return CGUIBuiltinsUtils::ExecuteAction(exec, targetItem);
    }
    else
    {
      // build a playmedia execute string for given target and exec this
      return CGUIBuiltinsUtils::ExecutePlayMediaAskResume(targetItem);
    }
  }
  return true;
}

bool CDirectoryProvider::OnInfo(const std::shared_ptr<CGUIListItem>& item)
{
  const auto fileItem{std::static_pointer_cast<CFileItem>(item)};
  const auto targetItem{fileItem->IsFavourite()
                            ? CServiceBroker::GetFavouritesService().ResolveFavourite(*fileItem)
                            : fileItem};

  return CGUIContentUtils::ShowInfoForItem(*targetItem);
}

bool CDirectoryProvider::OnContextMenu(const std::shared_ptr<CGUIListItem>& item)
{
  const auto fileItem{std::static_pointer_cast<CFileItem>(item)};
  const std::string target{GetTarget(*fileItem)};
  if (!target.empty())
    fileItem->SetProperty("targetwindow", target);

  return CONTEXTMENU::ShowFor(fileItem, CContextMenuManager::MAIN);
}

bool CDirectoryProvider::IsUpdating() const
{
  {
    std::unique_lock lock(m_section);
    if (m_jobID || m_jobPending || m_updateState == UpdateState::DONE ||
        m_updateState == UpdateState::INVALIDATED)
      return true;
  }

  std::unique_lock subscriptionLock(m_subscriptionSection);
  return m_subscriber && !m_subscriber->IsReadyToUse();
}

bool CDirectoryProvider::UpdateURL()
{
  // Evaluated before m_section is taken - see the lock order rule at the top of this file.
  const std::string value{m_url.GetLabel(GetParentId(), false)};
  {
    std::unique_lock lock(m_section);
    if (value == m_currentUrl)
      return false;

    m_currentUrl = value;
  }

  std::unique_lock subscriptionLock(m_subscriptionSection);
  m_subscriber = GetSubscriber(value, *this);
  return true;
}

bool CDirectoryProvider::UpdateLimit()
{
  // Evaluated before m_section is taken - see the lock order rule at the top of this file.
  const unsigned int value = m_limit.GetIntValue(GetParentId());

  std::unique_lock lock(m_section);
  if (value == m_currentLimit)
    return false;

  m_currentLimit = value;
  return true;
}

bool CDirectoryProvider::UpdateBrowse()
{
  // Evaluated before m_section is taken - see the lock order rule at the top of this file.
  const std::string stringValue{m_browse.GetLabel(GetParentId(), false)};

  std::unique_lock lock(m_section);
  BrowseMode value{m_currentBrowse};
  if (StringUtils::EqualsNoCase(stringValue, "always"))
    value = BrowseMode::ALWAYS;
  else if (StringUtils::EqualsNoCase(stringValue, "auto"))
    value = BrowseMode::AUTO;
  else if (StringUtils::EqualsNoCase(stringValue, "never"))
    value = BrowseMode::NEVER;

  if (value == m_currentBrowse)
    return false;

  m_currentBrowse = value;
  return true;
}

bool CDirectoryProvider::UpdateSort()
{
  // Evaluated before m_section is taken - see the lock order rule at the top of this file.
  SortBy sortMethod(SortUtils::SortMethodFromString(m_sortMethod.GetLabel(GetParentId(), false)));
  SortOrder sortOrder(SortUtils::SortOrderFromString(m_sortOrder.GetLabel(GetParentId(), false)));
  if (sortOrder == SortOrder::NONE)
    sortOrder = SortOrder::ASCENDING;

  std::unique_lock lock(m_section);
  if (sortMethod == m_currentSort.sortBy && sortOrder == m_currentSort.sortOrder)
    return false;

  m_currentSort.sortBy = sortMethod;
  m_currentSort.sortOrder = sortOrder;
  m_currentSort.sortAttributes = SortAttributeIgnoreFolders;

  if (CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
          CSettings::SETTING_FILELISTS_IGNORETHEWHENSORTING))
    m_currentSort.sortAttributes =
        static_cast<SortAttribute>(m_currentSort.sortAttributes | SortAttributeIgnoreArticle);

  return true;
}
