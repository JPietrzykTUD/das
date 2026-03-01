#include <span>
#include <filesystem>
#include <iostream>
#include <array>
#include <vector>

#include "transform/dedup/planner/cost_model.hpp"
#include "transform/dedup/planner/planner_types.hpp"
#include "transform/dedup/planner/planner.hpp"
#include "transform/dedup/memory/delta_column.hpp"
#include "transform/dedup/delta/encode.hpp"

#ifndef CHUNKSIZE_IN_BYTES
#define CHUNKSIZE_IN_BYTES 4096
#endif



const auto relative_data_files = std::array<std::filesystem::path, 11>{
    // -> alleria
    std::filesystem::path{"imdb"} /  "processed_data" / "aka_name" / "surname_pcode" / "data.bin",
    std::filesystem::path{"imdb"} /  "processed_data" / "aka_title" / "kind_id" / "data.bin",
    std::filesystem::path{"imdb"} /  "processed_data" / "cast_info" / "note" / "data.bin",
    std::filesystem::path{"stack"} / "processed_data" / "so_user" / "reputation" / "data.bin",

    // -> nerzhul
    std::filesystem::path{"imdb"} /  "processed_data" / "movie_companies" / "note" / "data.bin",
    std::filesystem::path{"imdb"} /  "processed_data" / "movie_info" / "info" / "data.bin",
    std::filesystem::path{"imdb"} /  "processed_data" / "name" / "imdb_index" / "data.bin",
    std::filesystem::path{"imdb"} /  "processed_data" / "name" / "surname_pcode" / "data.bin",

    // -> arthas
    std::filesystem::path{"imdb"} /  "processed_data" / "title" / "season_nr" / "data.bin",
    std::filesystem::path{"stack"} / "processed_data" / "account" / "location" / "data.bin",
    std::filesystem::path{"stack"} / "processed_data" / "comment" / "score" / "data.bin"
    
};


template <class PlanConfigT>
bool write_and_verify(
    Column<CHUNKSIZE_IN_BYTES> const & column,
    ChunkDeltaPlan const & plan,
    PlanConfigT const & plan_config,
    std::filesystem::path const & plan_output_path
) {
    /* ChunkDeltaDeduplicator<std::remove_cvref_t<decltype(plan_config)>> deduplicator;
    auto working_column = Column<CHUNKSIZE_IN_BYTES>::deep_copy(column);
    auto original_planned_delta_column = deduplicator.encode(std::move(working_column), plan, true); */
    
    std::ofstream plan_output_stream(plan_output_path, std::ios::binary);
    if (!plan_output_stream.is_open()) {
        throw std::runtime_error("Failed to open plan output file: " + plan_output_path.string());
    }
    if (!plan.serialize(plan_output_stream)) {
        throw std::runtime_error("Failed to serialize plan to file: " + plan_output_path.string());
    }    
    plan_output_stream.close();

    // sanity check: deserialize and verify that the deduplicated columns are equal
    /* std::ifstream plan_input_stream(plan_output_path,  std::ios::binary);
    if (!plan_input_stream.is_open()) {
        throw std::runtime_error("Failed to open plan input file: " + plan_output_path.string());
    }
    auto const deserialized_plan = ChunkDeltaPlan::deserialize(plan_input_stream);
    plan_input_stream.close();
    auto reserialized_working_column = Column<CHUNKSIZE_IN_BYTES>::deep_copy(column);
    auto reserialized_planned_delta_column = deduplicator.encode(std::move(reserialized_working_column), deserialized_plan, true);
    for (auto const & [original_chunk, reserialized_chunk]: std::views::zip(
        original_planned_delta_column.chunks(),
        reserialized_planned_delta_column.chunks()
    )) {
        if (original_chunk.is_encoded() != reserialized_chunk.is_encoded()) {
            throw std::runtime_error("Mismatch in chunk encoding status after plan serialization/deserialization");
        }
        if (original_chunk.parent_id() != reserialized_chunk.parent_id()) {
            throw std::runtime_error("Mismatch in chunk parent ID after plan serialization/deserialization");
        }
        if (original_chunk.mirror_parent_id() != reserialized_chunk.mirror_parent_id()) {
            throw std::runtime_error("Mismatch in chunk mirror parent ID after plan serialization/deserialization");
        }
        if (original_chunk.is_mirror() != reserialized_chunk.is_mirror()) {
            throw std::runtime_error("Mismatch in chunk mirror status after plan serialization/deserialization");
        }
        if (original_chunk.children_count() != reserialized_chunk.children_count()) {
            throw std::runtime_error("Mismatch in chunk children count after plan serialization/deserialization");
        }
        if (original_chunk.physical_size() != reserialized_chunk.physical_size()) {
            throw std::runtime_error("Mismatch in chunk element count after plan serialization/deserialization");
        }
        if (original_chunk != reserialized_chunk) {
            throw std::runtime_error("Mismatch in chunk data after plan serialization/deserialization");
        }
    } */
    return true;
}

auto plan_chain_unbound(
    Column<CHUNKSIZE_IN_BYTES> const & column,
    size_t const reject_delta_count,
    size_t const min_distance,
    size_t const max_distance,
    std::filesystem::path const & out_path
) {

    ChunkDeltaPlanConfig<
        uint64_t, 
        CHUNKSIZE_IN_BYTES, 
        linear_access, 
        PageDeltaCount, 
        CostEstimateFun
    > plan_config(
        PageDeltaCount{}, CostEstimateFun{}, 
        1, 
        reject_delta_count, 
        min_distance,
        std::numeric_limits<size_t>::max()
    );

    auto plan = plan_linear_chunk_delta_deduplication_concurrent(column, plan_config, max_distance, 0, false);
    if (!write_and_verify(column, plan, plan_config, out_path)) {
        throw std::runtime_error("Plan verification failed for output file: " + out_path.string());
    }
    return plan;
}

auto plan_chain_unbound_sane(
    Column<CHUNKSIZE_IN_BYTES> const & column,
    size_t const reject_delta_count,
    size_t const min_distance,
    size_t const max_distance,
    std::filesystem::path const & out_path
) {

    ChunkDeltaPlanConfig<
        uint64_t, 
        CHUNKSIZE_IN_BYTES, 
        linear_access, 
        PageDeltaCount, 
        CostEstimateFun
    > plan_config(
        PageDeltaCount{}, CostEstimateFun{}, 
        1, 
        reject_delta_count, 
        min_distance,
        std::numeric_limits<size_t>::max()
    );

    auto plan = plan_linear_chunk_delta_deduplication(column, plan_config, max_distance, 0, false);
    return plan;
}

auto plan_chain_bound(
    Column<CHUNKSIZE_IN_BYTES> const & column,
    size_t const reject_delta_count,
    size_t const min_distance,
    size_t const max_distance,
    size_t const max_chain_length,
    std::filesystem::path const & out_path
) {

    ChunkDeltaPlanConfig<
        uint64_t, 
        CHUNKSIZE_IN_BYTES, 
        linear_access, 
        PageDeltaCount, 
        CostEstimateFun
    > plan_config(
        PageDeltaCount{}, CostEstimateFun{}, 
        1, 
        reject_delta_count, 
        min_distance, 
        max_chain_length
    );

    auto plan = plan_linear_chunk_delta_deduplication(
        column, 
        plan_config, 
        max_distance,
        0, 
        false
    );

    auto plan_parallel = plan_linear_chunk_delta_deduplication_concurrent_chain_aware(
        column, 
        plan_config, 
        max_distance,
        0, 
        false
    );
    for (size_t i = 0; i < plan.parents.size(); ++i) {
        if (plan.parents[i] != plan_parallel.parents[i]) {
            std::cerr << "Mismatch in parent index for chunk " << i << ": "
                      << "sequential parent = " << plan.parents[i] << ", "
                      << "parallel parent = " << plan_parallel.parents[i] << std::endl;
            throw std::runtime_error("Plan mismatch between sequential and parallel chain-aware planner");
        }
    }

    if (!write_and_verify(column, plan, plan_config, out_path)) {
        throw std::runtime_error("Plan verification failed for output file: " + out_path.string());
    }
    ChunkDeltaPlanMetrics metrics(plan);
    return metrics.max_chain_length;
}


void plan_and_serialize(
    std::filesystem::path const & binary_data_path, 
    std::filesystem::path const & plan_output_base_path
) {
    auto column = Column<CHUNKSIZE_IN_BYTES>::create_from_file(binary_data_path, std::align_val_t{64});

    auto const column_path = binary_data_path.parent_path();
    auto const table_path = column_path.parent_path();
    auto const database_path = table_path.parent_path().parent_path();

    
    for (size_t reject_delta_count = 409; reject_delta_count >= 1 ; --reject_delta_count) {
        for (size_t min_distance = 1; min_distance <= 8; ++min_distance) {
            auto fqnd_name =  "dedupPlan_" + 
                        database_path.filename().string() + 
                        "_" + table_path.filename().string() + 
                        "-" + column_path.filename().string() + 
                        "_smax-" + std::to_string(reject_delta_count) + 
                        "_dmin-" + std::to_string(min_distance);            
            size_t max_distance = 16;
            
            for (size_t max_distance = 16; max_distance <= std::min(column.num_chunks(), static_cast<size_t>(16384));) {
                std::cout   << database_path.filename().string() << "."
                            << table_path.filename().string() << "."
                            << column_path.filename().string()
                            << ": SimilarityThreshold = " << std::setw(3) << reject_delta_count
                            << ", Window = [" << min_distance << ", " << std::setw(5) << max_distance << "]"
                            << ", MaxChainLength = " << std::setw(6) << "INF" << "\r" << std::flush;
                            

                
                auto const concurrent_plan = plan_chain_unbound(
                    column,
                    reject_delta_count, 
                    min_distance, 
                    max_distance, 
                    plan_output_base_path / (fqnd_name + "_dmax-" + std::to_string(max_distance) + "_lmax-INF.bin")
                );
                // auto const sequential_plan = plan_chain_unbound_sane(
                //     column,
                //     reject_delta_count, 
                //     min_distance, 
                //     max_distance, 
                //     plan_output_base_path / (fqnd_name + "_dmax-" + std::to_string(max_distance) + "_lmax-INF_sane.bin")
                // );
                
                ChunkDeltaPlanMetrics concurrent_metrics(concurrent_plan);
                // ChunkDeltaPlanMetrics sequential_metrics(sequential_plan);
                // if (sequential_plan.get_max_chain_length() != sequential_metrics.max_chain_length) {
                //     std::cerr << "(SEQUENTIAL) Mismatch in ad hoc generated and computed max chain length for "
                //               << fqnd_name 
                //               << " with window [" << min_distance << ", " << max_distance << "]"
                //               << ": "
                //               << sequential_plan.get_max_chain_length() << " != " << sequential_metrics.max_chain_length
                //               << std::endl;
                //     throw std::runtime_error("!!!");
                // }
                // if (concurrent_metrics.max_chain_length != sequential_metrics.max_chain_length) {
                //     std::cerr << "Mismatch in max chain length between concurrent and linear plan for "
                //               << fqnd_name 
                //               << " with window [" << min_distance << ", " << max_distance << "]"
                //               << ": "
                //               << concurrent_metrics.max_chain_length << " != " << sequential_metrics.max_chain_length
                //               << std::endl;
                //     throw std::runtime_error("!!!");
                // }

                size_t max_unbound_chain_length = concurrent_metrics.max_chain_length;
                
                for (size_t chain_length = 2; chain_length <= max_unbound_chain_length; chain_length *= 2) {
                    std::cout   << database_path.filename().string() << "."
                            << table_path.filename().string() << "."
                            << column_path.filename().string()
                            << ": SimilarityThreshold = " << std::setw(3) << reject_delta_count
                            << ", Window = [" << min_distance << ", " << std::setw(5) << max_distance << "]"
                            << ", MaxChainLength = " << std::setw(6) << max_unbound_chain_length
                            << ", Testing ChainLength = ";
                    for (auto x = 2; x <= chain_length; x *=2) {
                        if (x > 2) std::cout << ", ";
                        std::cout << x;
                    }
                    std::cout << "\r" << std::flush;
                    auto bound_max_chain_length = plan_chain_bound(
                        column, 
                        reject_delta_count, 
                        min_distance, 
                        max_distance,
                        chain_length,
                        plan_output_base_path / (fqnd_name + "_dmax-" + std::to_string(max_distance) + "_lmax-" + std::to_string(chain_length) + ".bin")
                    );
                    if(chain_length < bound_max_chain_length) {
                        throw std::logic_error(std::format("Chain length limit did not work. Max chain length is {}, but limit was {}", bound_max_chain_length, chain_length));
                    }
                }
                std::cout << std::endl;

                if (max_distance < 1024) {
                    max_distance *=2;
                } else {
                    max_distance += 1024;
                }
            }
        }
    }
    
}

int main(int argc, char* argv[]) {

    if (argc < 3) {
        std::cerr << "Usage: " << argv[0] << " <data_directory path> <plan_output_base_path>" << std::endl;
        return 1;
    }
    std::filesystem::path start_path = argv[1];
    std::filesystem::path const plan_output_base_path = argv[2];
    std::filesystem::create_directories(plan_output_base_path);

    for (auto const& relative_data_file : relative_data_files) {
        if (!std::filesystem::is_regular_file(start_path / relative_data_file)) {
            throw std::runtime_error("Data file not found: " + (start_path / relative_data_file).string());
        }
    }

    for (size_t i = 0; i < relative_data_files.size(); ++i) {
        std::cout << "[" << std::setw(2) << i << "]: ";
        // get file size of each data file
        auto const file_size = std::filesystem::file_size(start_path / relative_data_files[i]);
        std::cout << relative_data_files[i] << " (" << file_size << " bytes)" << std::endl;
    }
    std::cout << "Choose files to process (comma-separated indices, e.g. 0,2,5): ";
    std::string line;
    std::getline(std::cin, line);
    std::istringstream iss(line);
    std::vector<size_t> indices;
    std::string token;
    while (std::getline(iss, token, ',')) {
        indices.push_back(std::stoul(token));
    }
    std::vector<std::filesystem::path> selected_data_files;
    for (auto index : indices) {
        if (index >= relative_data_files.size()) {
            std::cerr << "Invalid index: " << index << std::endl;
            return 1;
        }
        selected_data_files.push_back(relative_data_files[index]);
    }    
    for (auto const& relative_data_file : selected_data_files) {
        auto const binary_data_path = start_path / relative_data_file;
        plan_and_serialize(binary_data_path, plan_output_base_path);
    }
    return 0;
}
