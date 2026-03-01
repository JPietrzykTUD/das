#include <vector>
#include <thread>
#include <cstdint>
#include <cstddef>
#include <ranges>
#include <span>
#include <iterator>
#include <numeric>
#include <algorithm>
#include <limits>
#include <unordered_map>
#include <fstream>
#include <iostream>
#include <filesystem>
#include <string>
#include <stdexcept>
#include <nlohmann/json.hpp>
#include "transform/dedup/planner/cost_model.hpp"
#include "transform/dedup/planner/planner_types.hpp"
#include "transform/dedup/planner/planner.hpp"
#include "transform/dedup/memory/delta_column.hpp"
#include "transform/dedup/delta/encode.hpp"

#ifndef CHUNKSIZE_IN_BYTES
#define CHUNKSIZE_IN_BYTES 4096
#endif

struct DeduplicationSize {
    size_t original_size;
    size_t de2dup_size;
    size_t ksm_size;
};

DeduplicationSize get_page_dedup_size(
    std::span<const uint64_t> data, 
    size_t page_index, 
    size_t page_element_count, 
    size_t max_page_count_distance
) {
    if (page_index == 0) {
        // printf("Sanity check for page index 0: data size = %zu, page element count = %zu\n", data.size(), page_element_count);
        if (data.size() < page_element_count) {
            // printf("Data size is smaller than page element count, returning original size (%zu) for sanity check\n", data.size() * sizeof(uint64_t) );
            return {data.size() * sizeof(uint64_t), data.size() * sizeof(uint64_t), data.size() * sizeof(uint64_t)};
        }
        // printf("Sanity check for page index 0 passed, returning original size (%zu) for sanity check\n", page_element_count * sizeof(uint64_t));
        return {page_element_count * sizeof(uint64_t), page_element_count * sizeof(uint64_t), page_element_count * sizeof(uint64_t)};
    }
    size_t current_page_start = page_index * page_element_count;
    size_t current_page_end = std::min(current_page_start + page_element_count, data.size());
    size_t current_page_count = current_page_end - current_page_start;
    size_t current_page_size = current_page_count * sizeof(uint64_t);
    size_t occupied_memory_size = page_element_count * sizeof(uint64_t);
    std::span<const uint64_t> current_page(
        std::next(data.cbegin(), current_page_start),
        current_page_count
    );

    size_t prev_page_de2dup_start = ((page_index > max_page_count_distance) && (max_page_count_distance < std::numeric_limits<size_t>::max())) ? ((page_index - max_page_count_distance) * page_element_count) : 0;
    // get span [prev_page_start, current_page_start) in chunks of page_element_count
    std::span<const uint64_t> prev_data_de2dup_complete(
        std::next(data.cbegin(), prev_page_de2dup_start), 
        current_page_start - prev_page_de2dup_start
    );
    std::span<const uint64_t> prev_data_ksm_to_de2dup(
        data.cbegin(),
        prev_page_de2dup_start
    );
    size_t de2dup_best_delta_count = std::numeric_limits<size_t>::max();
    for (auto const & page: std::views::chunk(prev_data_de2dup_complete, page_element_count)) {
        size_t delta_count = 0;
        auto const comparing_element_count = std::min(page.size(), current_page.size());
        // if (comparing_element_count < page.size()) {
            // std::cout << "@@@ Comparing element count (" << comparing_element_count << ") is smaller than current page size (" << current_page.size() << ") for page index " << page_index << ", skipping this page for de2dup delta count calculation\n";
        // }
        for (auto const [ref_value, current_value]: std::views::zip(page, current_page.subspan(0, comparing_element_count))) {
            if (ref_value != current_value) {
                delta_count++;
            }
        }
        if (delta_count < de2dup_best_delta_count) {
            de2dup_best_delta_count = delta_count;
        }
        if (de2dup_best_delta_count == 0) {
            break; // cannot do better than this
        }
    }
    size_t ksm_best_delta_count = de2dup_best_delta_count;
    if (ksm_best_delta_count != 0) {
        for (auto const & page: std::views::chunk(prev_data_ksm_to_de2dup, page_element_count)) {
            size_t delta_count = 0;
            auto const comparing_element_count = std::min(page.size(), current_page.size());
            for (auto const [ref_value, current_value]: std::views::zip(page, current_page.subspan(0, comparing_element_count))) {
                if (ref_value != current_value) {
                    delta_count++;
                }
            }
            if (delta_count < ksm_best_delta_count) {
                ksm_best_delta_count = delta_count;
            }
            if (ksm_best_delta_count == 0) {
                break; // cannot do better than this
            }
        }
    }

    size_t ksm_required_size = (ksm_best_delta_count == 0) ? 0 : current_page_size;
    size_t de2dup_tmp_size = de2dup_best_delta_count * (sizeof(uint64_t) + sizeof(uint16_t));
    size_t de2dup_required_size = (de2dup_tmp_size < current_page_size) ? de2dup_tmp_size : current_page_size;

    return {current_page_size, de2dup_required_size, ksm_required_size};
}


std::vector<DeduplicationSize> get_page_dedup_sizes(
    std::span<const std::uint64_t> data,
    std::size_t page_element_count,
    std::size_t max_page_count_distance
) {
    if (page_element_count == 0) {
        return {{0,0,0}};
    }
    if (data.empty()) {
        return {{0,0,0}};
    }

    const std::size_t total_size = data.size() * sizeof(std::uint64_t);
    const std::size_t page_count =
        data.size() / page_element_count + ((data.size() % page_element_count) ? 1 : 0);

    std::vector<DeduplicationSize> size_per_page(page_count, {0,0,0});

    std::size_t concurrency = std::max<std::size_t>(1, std::thread::hardware_concurrency() >> 1);
    concurrency = std::min(concurrency, page_count);

    auto worker = [&](std::size_t tid) {
        for (std::size_t page_id = tid; page_id < page_count; page_id += concurrency) {
            size_per_page[page_id] = get_page_dedup_size(
                data, page_id, page_element_count, max_page_count_distance
            );
        }
    };

    std::vector<std::thread> pool;
    pool.reserve(concurrency);
    for (std::size_t tid = 0; tid < concurrency; ++tid) pool.emplace_back(worker, tid);
    for (auto& t : pool) t.join();

    return size_per_page;
}

template <class ColumnT>
std::vector<double> get_top_frequencies_per_position_global(
    ColumnT const & data,
    std::size_t page_element_count
) {
    std::vector<double> top_frequencies(page_element_count, 0.0);
    if (page_element_count == 0) return top_frequencies;

    std::size_t concurrency = std::max<std::size_t>(1, std::thread::hardware_concurrency() >> 1);
    concurrency = std::min(concurrency, page_element_count);

    auto worker = [&](std::size_t tid) {
        size_t position = tid;
        std::vector<std::unordered_map<std::uint64_t, std::size_t>> frequencies_per_position(page_element_count);
        std::vector<std::pair<std::size_t, std::size_t>> samples_and_max_freq_per_position(page_element_count, {0,0});
        for (auto span: data.template spans<uint64_t>()){
            size_t position_offset = 0;
            for (size_t position = tid; position < span.size(); position += concurrency) {
                auto &frequency_map = frequencies_per_position[position_offset];
                auto & [samples, max_frequency] = samples_and_max_freq_per_position[position_offset];
                auto & current_frequency = frequency_map[span[position]];
                ++current_frequency;
                if (current_frequency > max_frequency) {
                    max_frequency = current_frequency;
                }
                ++samples;
                ++position_offset;
            }
        }
        size_t position_offset = 0;
        for (size_t position = tid; position < page_element_count; position += concurrency) {
            auto & [samples, max_frequency] = samples_and_max_freq_per_position[position_offset];
            top_frequencies[position] = samples ? (static_cast<double>(max_frequency) / static_cast<double>(samples)) : 0.0;
            ++position_offset;
        }
    };

    std::vector<std::thread> pool;
    pool.reserve(concurrency);
    for (std::size_t tid = 0; tid < concurrency; ++tid) pool.emplace_back(worker, tid);
    for (auto &t : pool) t.join();

    return top_frequencies;
}

void process_file(
    std::string const & db_name,
    std::string const & table_name,
    std::string const & column_name,
    std::string const & column_path,
    size_t byte_length,
    size_t distinct_count,
    std::ofstream & detail_out_file,
    std::string const & delimiter,
    std::ofstream & page_info_csv_out_file
) {
    auto column = Column<CHUNKSIZE_IN_BYTES>::create_from_file(column_path, std::align_val_t{64});
    size_t const element_count = byte_length / sizeof(uint64_t);
    
    std::cout << "Analyzing: " << db_name << "." << table_name << "." << column_name
              << " (" << byte_length << " bytes, distinct: " << distinct_count << ", page count: " << column.num_chunks() << ")\n";
    size_t page_element_count = 4096 / sizeof(uint64_t);
    nlohmann::json information = {
        {"database", db_name},
        {"table_name", table_name},
        {"column_name", column_name},
        {"byte_length", byte_length},
        {"distinct_count", distinct_count},
        {"chunk_size", CHUNKSIZE_IN_BYTES},
        {"num_chunks", column.num_chunks()}
    };
    ChunkDeltaPlanConfig<
        uint64_t, 
        CHUNKSIZE_IN_BYTES, 
        linear_access, 
        PageDeltaCount, 
        CostEstimateFun
    > de2dup_plan_config(
        PageDeltaCount{}, CostEstimateFun{}, 
        /*partition_count*/1, 
        /*reject_delta_count*/ 410, 
        /*min_distance*/ 1, 
        /*max_chain_length*/std::numeric_limits<size_t>::max()
    );
    auto de2dup_plan_parallel = plan_linear_chunk_delta_deduplication_concurrent(
        column, 
        de2dup_plan_config,
        16*1024,
        0, 
        false
    );
    ChunkDeltaPlanConfig<
        uint64_t, 
        CHUNKSIZE_IN_BYTES, 
        linear_access, 
        PageDeltaCount, 
        CostEstimateFun
    > ksm_plan_config(
        PageDeltaCount{}, CostEstimateFun{}, 
        /*partition_count*/1, 
        /*reject_delta_count*/ 1, 
        /*min_distance*/ 1, 
        /*max_chain_length*/std::numeric_limits<size_t>::max()
    );
    auto ksm_plan_parallel = plan_linear_chunk_delta_deduplication_concurrent(
        column, 
        ksm_plan_config,
        unbounded,
        0, 
        false
    );
    {
        // sanity check
        std::ifstream column_file(column_path, std::ios::binary);
        if (!column_file) {
            std::cerr << "Error opening file: " << column_path << "\n";
            exit(1);
        }
        auto file_size = std::filesystem::file_size(column_path);
        if (file_size != byte_length) {
            std::cerr << "File size does not match byte length for column: " << column_path << "\n";
            exit(1);
        }
        if (byte_length == 0) {
            std::cerr << "Byte length is zero for column: " << column_path << "\n";
            exit(2);
        }
        if (byte_length % sizeof(uint64_t) != 0) {
            std::cerr << "Byte length is not a multiple of 8 for column: " << column_path << "\n";
            exit(3);
        }
        size_t const element_count = byte_length / sizeof(uint64_t);
        std::vector<uint64_t> data_vector(element_count);
        column_file.read(
            reinterpret_cast<char*>(data_vector.data()), 
            static_cast<std::streamsize>(byte_length));
        if (!column_file) {
            std::cerr << "Error reading file: " << column_path << "\n";
            exit(4);
        }
        auto page_sizes = get_page_dedup_sizes(
            std::span<const uint64_t>(data_vector), 
            page_element_count, 
            16*1024 // max_page_count_distance
        );

        for (auto&& [page_index, sanity_sizes] : std::views::enumerate(page_sizes)){
            size_t sanity_de2dup_size = sanity_sizes.de2dup_size;
            size_t sanity_ksm_size = sanity_sizes.ksm_size;

            size_t planned_de2dup_size = de2dup_plan_parallel.template get_size_per_chunk<CHUNKSIZE_IN_BYTES, sizeof(uint64_t) + sizeof(uint16_t)>(page_index);
            size_t planned_ksm_size = ksm_plan_parallel.template get_size_per_chunk<CHUNKSIZE_IN_BYTES, sizeof(uint64_t) + sizeof(uint16_t)>(page_index);

            if (planned_de2dup_size != sanity_de2dup_size) {
                std::cerr << "Sanity check failed for de2dup size at page index "<< page_index << ": planned " << planned_de2dup_size << " vs sanity " << sanity_de2dup_size << "\n";
                exit(5);
            }
            if (planned_ksm_size != sanity_ksm_size) {
                std::cerr << "Sanity check failed for ksm size at page index "<< page_index << ": planned " << planned_ksm_size << " vs sanity " << sanity_ksm_size << "\n";
                exit(6);
            }
            page_info_csv_out_file << db_name << delimiter
                                   << table_name << delimiter
                                   << column_name << delimiter
                                   << page_index << delimiter
                                   << sanity_sizes.original_size << delimiter
                                   << sanity_sizes.de2dup_size << delimiter
                                   << sanity_sizes.ksm_size << "\n";
        }
    }



    ChunkDeltaPlanMetrics de2dup_plan_metrics(de2dup_plan_parallel);
    auto de2dup_metrics = de2dup_plan_metrics.to_json();
    auto const de2dup_delta_bytes = de2dup_metrics["total_delta_count"].get<size_t>() * (sizeof(uint64_t) + sizeof(uint16_t));
    de2dup_metrics.update({
        {"reject_delta_count", 1},
        {"min_distance", 1},
        {"max_chain_length", std::numeric_limits<size_t>::max()},
        {"partition_count", 1},
        {"chunk_size", CHUNKSIZE_IN_BYTES},
        {"max_distance", std::numeric_limits<size_t>::max()},
        {"num_chunks", column.num_chunks()},
        {"delta_bytes", de2dup_delta_bytes},
        {"compression_rate", (byte_length > 0) ? static_cast<double>(byte_length) / static_cast<double>(de2dup_delta_bytes) : 1.0}
    });
    information["de2dup"] = de2dup_metrics;
    ChunkDeltaPlanMetrics ksm_plan_metrics(ksm_plan_parallel);
    auto ksm_metrics = ksm_plan_metrics.to_json();
    auto const ksm_delta_bytes = ksm_metrics["total_delta_count"].get<size_t>() * (sizeof(uint64_t) + sizeof(uint16_t));
    ksm_metrics.update({
        {"reject_delta_count", 1},
        {"min_distance", 1},
        {"max_chain_length", std::numeric_limits<size_t>::max()},
        {"partition_count", 1},
        {"chunk_size", CHUNKSIZE_IN_BYTES},
        {"max_distance", std::numeric_limits<size_t>::max()},
        {"num_chunks", column.num_chunks()},
        {"delta_bytes", ksm_delta_bytes},
        {"compression_rate", (byte_length > 0) ? static_cast<double>(byte_length) / static_cast<double>(ksm_delta_bytes) : 1.0}
    });
    information["ksm"] = ksm_metrics;

    std::vector<double> top_frequencies = get_top_frequencies_per_position_global(column, page_element_count);
    double mean_top_freq = std::accumulate(top_frequencies.begin(), top_frequencies.end(), 0.0) / static_cast<double>(top_frequencies.size());
    information["top_frequencies_mean"] = mean_top_freq;
    for (size_t i = 0; i < top_frequencies.size(); ++i) {
        information["top_frequencies"].push_back({{"at", i}, {"frequency", top_frequencies[i]}});
    }
    detail_out_file << information.dump() << "\n";
    detail_out_file.flush();


    

}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "Usage: " << argv[0] << " <data_directory path> <out_path>" << std::endl;
        return 1;
    }
    const std::string delimiter = "\t";

    const std::filesystem::path start_path = argv[1];
    const std::filesystem::path out_path = argv[2];
    const std::filesystem::path detailed_out_path = out_path / "analysis_db_stats.json";
    
    // check if out_path exists, if so, open for appending, else create new file
    std::ofstream detailed_out_file;
    detailed_out_file.open(detailed_out_path);
    if (!detailed_out_file) {
        std::cerr << "Error opening output file: " << detailed_out_path << "\n";
        return 1;
    }    

    const std::filesystem::path page_info_csv_path = out_path / "analysis_page_info.csv";
    std::ofstream page_info_csv_out_file;
    page_info_csv_out_file.open(page_info_csv_path);
    if (!page_info_csv_out_file) {
        std::cerr << "Error opening output file: " << page_info_csv_path << "\n";
        return 1;
    }
    page_info_csv_out_file  << "db_name" << delimiter
                            << "table_name" << delimiter 
                            << "column_name" << delimiter 
                            << "page_index" << delimiter 
                            << "original_size" << delimiter 
                            << "de2dup_size" << delimiter 
                            << "ksm_size\n";

    const auto opts = std::filesystem::directory_options::skip_permission_denied;
    std::error_code ec;

    const std::filesystem::path roots[] = {
        start_path / "imdb" / "processed_data",
        start_path / "stack" / "processed_data"
    };
    for (const auto & root: roots) {
        for (std::filesystem::directory_iterator it(root, opts, ec), end; it != end; it.increment(ec)) {
            if (ec) { ec.clear(); continue; }
            if (it->is_directory(ec) && !ec) {
                const std::filesystem::path& dir_path = it->path();
                auto table_json_path = dir_path / "table.json";
                if (!std::filesystem::exists(table_json_path)) {
                    std::cerr << "Warning: table.json (" << table_json_path.string() << ")"
                              << " not found for directory: " << dir_path.string() << "\n";
                    return 4;
                }
                std::ifstream table_json_file(table_json_path);
                nlohmann::json json_parser;
                table_json_file >> json_parser;
                auto const row_count = json_parser["row_count"].get<size_t>();
                auto & columns = json_parser["columns"];
                
                auto const db_name = dir_path.parent_path().parent_path().filename().string();
                auto const table_name = json_parser["name"].get<std::string>();
                for (int i = 0; i < (int)columns.size(); ++i) {
                    auto & column_info = columns[i];
                    auto const column_name = column_info["general_info"]["name"].get<std::string>();
                    auto const byte_length = column_info["byte_length"].get<size_t>();
                    auto const distinct_count = column_info["distinct_count"].get<size_t>();
                    auto const column_path = dir_path / column_info["bin_path"].get<std::string>();
                    std::ifstream column_file(column_path, std::ios::binary);
                    if (!column_file) {
                        std::cerr << "Error opening file: " << column_path << "\n";
                        exit(1);
                    }
                    auto file_size = std::filesystem::file_size(column_path);
                    if (file_size != byte_length) {
                        std::cerr << "File size does not match byte length for column: " << column_name << "\n";
                        exit(1);
                    }
                    if (byte_length == 0) {
                        std::cerr << "Byte length is zero for column: " << column_name << "\n";
                        exit(2);
                    }
                    if (byte_length % sizeof(uint64_t) != 0) {
                        std::cerr << "Byte length is not a multiple of 8 for column: " << column_name << "\n";
                        exit(3);
                    }
                    size_t const element_count = byte_length / sizeof(uint64_t);

                    std::vector<uint64_t> data_vector(element_count);
                    column_file.read(
                        reinterpret_cast<char*>(data_vector.data()), 
                        static_cast<std::streamsize>(byte_length));
                    if (!column_file) {
                        std::cerr << "Error reading file: " << column_path << "\n";
                    }
                    process_file(
                        db_name,
                        table_name,
                        column_name,
                        column_path.string(),
                        byte_length,
                        distinct_count,
                        detailed_out_file,
                        delimiter,
                        page_info_csv_out_file
                    );
                }

                table_json_file.close();
            } else {
                ec.clear();
            }
        }
    }
    
    detailed_out_file.close();
    page_info_csv_out_file.close();
    return 0;
}