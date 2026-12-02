#include "RetentionTransaction.h"
#include "RuntimeRetentionService.h"
#include <future>
#include <condition_variable>
#include <thread>
#include "ProfileConfigCatalog.h"
#include "text_to_text.h"
#include <cstdlib>
#include <iostream>

int main(int argc, char **argv) {
    if (argc != 3)
        return 2;
    AppPaths paths;
    std::wstring error;
    if (!ResolveAppPaths({std::filesystem::u8path(argv[1])}, GetExecutablePath(), paths, error))
        return 3;
    auto loaded = ProfileConfigCatalogLoader::Load(paths.ConfigFile());
    if (!loaded.IsLoaded())
        return 4;
    const auto &configs = loaded.catalog.configs;
    const auto &config = configs.begin()->second;
    HistoryRepository history;
    if (!history.Load(paths.HistoryFile(), configs))
        return 5;
    const auto rows = history.EntriesForConfig(config.configId);
    auto source = retention::Sources(config, *rows).at(0);
    if (std::string_view(argv[2])=="yield") {
        std::promise<void> entered;
        auto ready=entered.get_future();
        bool observed=false;
        RuntimeRetentionService service(history,paths.HistoryFile(),configs,paths,
            [&](const ProcessSpec&,std::stop_token token) {
                if (!observed) {
                    observed=true;
                    entered.set_value();
                    std::condition_variable_any wait;
                    std::mutex mutex;
                    std::unique_lock lock(mutex);
                    wait.wait_for(lock,token,std::chrono::seconds(4),[]{return false;});
                }
                ProcessResult result;
                result.status=ProcessStatus::Cancelled;
                return result;
            });
        BackupRequest request;
        request.config=config; request.sourcePath=source.path; request.world={config.configId,source.world};
        service.Request(request,rows->back());
        std::jthread background([&](std::stop_token token){service.Pump(token);});
        if (ready.wait_for(std::chrono::seconds(5))!=std::future_status::ready) return 9;
        const auto start=std::chrono::steady_clock::now();
        auto foreground=RuntimeRetentionService::Foreground();
        const auto elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-start);
        std::cout<<"Foreground wait after cancelling verification: "<<elapsed.count()<<" ms"<<std::endl;
        return elapsed<std::chrono::seconds(3)?0:10;
    }
    auto runner = ArchiveRunner::Resolve(config.zipPath, paths);
    try {
        auto plan = retention::Analyze(source, *rows, runner, paths, {});
        if (plan.blocked || plan.promotions.empty()) {
            std::cerr << plan.detail;
            return 6;
        }
        retention::Execute(
            plan, plan.deletions, plan.promotions.front(), false, runner, paths, history, paths.HistoryFile(),
            configs, {},
            [&](std::string_view stage) {
                if (stage == argv[2])
                    std::_Exit(73);
            },
            [&](const std::filesystem::path &directory) -> std::uintmax_t {
                return std::string_view(argv[2]) == "low-space" ? 0
                                                                : std::filesystem::space(directory).available;
            });
    } catch (const std::exception &e) {
        std::cerr << e.what();
        return 7;
    }
    return 8;
}
